# Raspberry Pi 5 I2S DMA failure at low ALSA buffer sizes

Status: kernel-protection mitigation implemented; drift measurement pending
hardware soak  
Last updated: 2026-09-05

## Mitigation implemented (branch `pi5-i2s-dma-mitigation`)

The playback stream is now opened free-running, so an xrun can no longer reach
the failing DMA restart path:

- `stop_threshold` is set to the ALSA boundary on the playback handle, so the
  kernel never issues `trigger(STOP)` on underrun and `snd_pcm_writei()` never
  returns `-EPIPE`. `silence_threshold`/`silence_size` make the kernel
  silence-fill played-out ring space, so a starved stream emits silence rather
  than replaying stale audio. Failure to apply either setting is fatal at open
  time rather than silently degrading.
- Starvation is detected in software with `snd_pcm_avail_update()` and
  corrected with `snd_pcm_forward()`, which only advances the application
  pointer and never touches the DMA engine.
- `recoverBoth()` is gone. Capture overruns are recovered with
  `snd_pcm_prepare()` on the capture handle alone; the playback stream is never
  dropped, prepared or restarted after it starts. The only remaining STOP is
  the final one in `close()`. Any playback error that would require a restart
  is treated as fatal instead.
- ALSA error codes are now discriminated (`-EINTR`/`-EAGAIN` retry,
  `-ESTRPIPE` resumes, `-EPIPE` recovers capture only) rather than all funneling
  into the same recovery path.
- `--xrun-policy freewheel|fail-fast` selects between self-healing operation
  and stopping at the first xrun for diagnosis. Both are kernel-safe.
- `EngineStats` publishes xrun/starvation/forward counters, cycle timing and
  playback occupancy through relaxed atomics, plus a lock-free event ring
  drained off the audio thread. All `fprintf` calls are gone from the audio
  loop. A `playbackRestarts` counter exists purely to assert the unsafe path is
  never taken.
- `DriftMonitor` samples occupancy at 1 Hz and reports the capture-versus-
  playback clock offset in ppm every 30 s, plus a run summary at exit.

Also fixed en route: capture and playback rate/period are tracked per handle
and a mismatch now fails `open()` (a single shared field previously let the
playback values silently overwrite the capture ones); the S16/S32/Float
playback conversions clip instead of wrapping on out-of-range input (S16 is the
live HiFiBerry path); playback priming is sized from the granted buffer and
checks its writes; and `mlockall()` is called now that the unit already grants
`LimitMEMLOCK=infinity`.

Config: the service unit ships `Restart=no` and a 256-frame default buffer
while this is under investigation.

**Clock-domain decoupling (branch `spsc-clock-decoupling`):** with the drift
measured at ~51 ppm and attributed to the clocks, the fix is implemented behind
`--decouple`. run() splits into a capture thread (read, NAM, push to a
lock-free SPSC ring) and a playback thread (pull through a 4-point Catmull-Rom
resampler, write), each paced by its own device clock. A PI servo on ring
occupancy trims the resampling ratio so the ~51 ppm deficit is generated
rather than accumulated; `--drift-ppm -51` seeds it so it starts locked
instead of hunting. Target ring fill is half a block (~1.3 ms added latency at
128 frames). The synchronous path is unchanged and remains the default, so the
two modes can be A/B'd on the same build:

```sh
./soak.sh --model <m.nam> --buffer 128 --minutes 120 --decouple --drift-ppm -51
```

Soak logs gain a `[drift] servo=... ring=...` line in decoupled mode; success
is ring-starved=0 with the servo parked near the measured offset. All
kernel-protection behavior (free-running playback, capture-only recovery)
applies identically in both modes. Not yet run on hardware.

## Hardware result (2026-09-06)

The mitigation holds, and the cause of the first xrun is now measured.

Two runs on the Pi 5, both `freewheel`, playing through the rig:

| | 256 frames | 128 frames | 64 frames |
|---|---|---|---|
| Period budget | 5.33 ms | 2.67 ms | 1.33 ms |
| Playback starvations | 3 | 5 | 8 |
| Starvation interval | ~105 s | ~52.4 s | ~26.0 s |
| Capture xruns | 0 | 0 | 0 |
| Peak cycle | 6.0-6.5 ms | 3.0-4.4 ms | 2.03-2.49 ms |
| Kernel DMA faults | none | none | none |
| Playback DMA restarts | 0 | 0 | 0 |

Audio was clean to the listener in both runs; the starvations were not audible
as dropouts.

**The kernel path is confirmed unreachable.** Underruns now occur, are absorbed
by the free-running stream, and the machine keeps playing. Previously the first
underrun at 128 frames oopsed the kernel within 10-30 s and required a reboot.

**The first xrun is clock drift, not scheduling.** The starvation intervals are
near-constant and scale exactly with buffer size: 52.8 s at a 128-frame buffer
(256-frame ring) and ~105 s at 256 (512-frame ring). Random scheduling misses
would not be periodic, and would not double when the buffer doubles. Each
interval drains one buffer's headroom:

```text
128 frames: 128 frames / 52.8 s = 2.424 frames/s -> 50.5 ppm
256 frames: 256 frames / 105.1 s = 2.436 frames/s -> 50.8 ppm
```

**Measured drift: approximately 51 ppm**, playback consuming faster than
capture supplies. A later run added a 64-frame data point, giving three buffer
sizes across a fourfold range:

| Buffer | Headroom | Interval | Frames/s | ppm |
|---|---|---|---|---|
| 64 | 64 | 26.02 s | 2.460 | 51.2 |
| 128 | 128 | 52.38 s | 2.443 | 50.9 |
| 256 | 256 | 105.1 s | 2.436 | 50.8 |

All three agree within 1 %, and the interval halves exactly as the buffer
halves. The figure is a property of the hardware, not of the buffer size.

The 64-frame run is also the strongest evidence that scheduling is not the
cause: peak cycle time was 2.03 ms against a 1.33 ms period budget, yet capture
still never overran and the starvation interval stayed as regular as at larger
buffers.

Headroom is not the constraint: peak cycle time was 3.0 ms against a 2.67 ms
period budget at 128 frames, and the excess is the blocking read rather than
DSP overrun, since capture never overran once in either run. Scheduling
hardening alone would therefore not fix this; it would only lengthen the
interval between starvations.

### Consequences

- Phase 3 (clock-domain decoupling with an adaptive resampler) is the correct
  next step, and the servo can be seeded with -50.6 ppm so it locks
  immediately.
- Phase 4 scheduling hardening is not on the critical path for 128-frame
  stability. It remains worthwhile for jitter margin.
- 50 ppm is large for two nominally 48 kHz clocks. Worth confirming which
  device is off nominal before assuming the figure is fixed; it may vary with
  temperature or between iRig units.

### Estimator rewritten after these runs

The first version fitted a least-squares line to playback occupancy. It
reported `(pending)` for an entire run, because its 120 s window always
contained a pointer resync and it refused to fit across one. Fitting the
longest clean run between resyncs fixed the silence but not the accuracy: the
second attempt reported -0.00, -54.64, -34.61, -11.39 and -77.03 ppm within
single runs whose true drift was a steady -51 ppm.

The signal was the problem, not the fit. Occupancy is sampled at an arbitrary
point in the read/write cycle, so it reads as a quantized near-constant -- the
logs show only `fill=64`, `fill=128`, `fill=244` and `fill=256` across a whole
run. A line through that is noise.

The estimator now measures the interval between resyncs instead. Each
starvation arrives after the drift has consumed exactly one buffer of headroom,
so headroom divided by interval is the rate difference directly, and it is
integrated over a whole buffer rather than sampled. It takes the median across
intervals so the truncated first interval (the run rarely begins at a resync)
does not skew the result.

Replaying the two logs through the new estimator gives -51.3 ppm (64 frames)
and -51.1 ppm (128 frames), matching the hand calculation. The unit tests
replay these same measured intervals.

## Summary

HexCaster can currently operate with the iRig HD 2 as its USB capture device
and the HiFiBerry Amp100 as its I2S playback device at 48 kHz with a 256-frame
ALSA period. A short test on the master branch allowed the service to be
started and stopped repeatedly at that setting.

At a 128-frame period, the same master-branch build starts successfully but,
after approximately 10 to 30 seconds, reports a playback xrun (`-EPIPE`,
"Broken pipe"). HexCaster then enters its existing ALSA recovery path. Repeated
playback recovery is followed by a kernel fault in the Raspberry Pi 5 RP1
DesignWare DMA path used by the HiFiBerry I2S output.

Once that kernel fault occurs, the playback device may remain unusable or
report `Device or resource busy` even though HexCaster has exited and `fuser`
finds no process holding `/dev/snd/*`. The machine must be rebooted to restore a
clean DMA/ALSA state.

This behavior is reproducible without the performance changes from the
`perf-optimizations` branch. Those changes are therefore not the root cause of
the low-buffer kernel failure, and performance work is intentionally out of
scope until this issue is understood.

## Tested system

- Host: Raspberry Pi 5 Model B Rev 1.1
- OS: Debian Trixie / Raspberry Pi packages
- Kernel: `6.18.39+rpt-rpi-2712`, package `1:6.18.39-1+rpt1`
- Architecture: AArch64
- Capture: iRig HD 2 over USB ALSA
- Playback: HiFiBerry Amp100 over I2S ALSA
- Sample rate: 48 kHz
- ALSA periods: 2
- Capture format observed: `S24_3LE`, mono
- Playback format observed: `S16_LE`, stereo
- DSP daemon: native C++ HexCaster standalone host

The Pi 5 boots the expected `/boot/firmware/kernel_2712.img`. No alternative
kernel was installed, and the configured APT repository offered the same
`6.18.39` package as both the installed and candidate version.

## Reproduction results

### 256-frame period

Using a clean branch from master, without the pending performance work:

- HexCaster started successfully.
- Audio operated normally during the short sanity test.
- The service could be stopped and started repeatedly.
- No DMA kernel fault was observed during that test.

This establishes 256 frames as the current provisional safe setting. It does
not yet establish indefinite stability: the 256-frame configuration still
needs a sustained soak test because a larger buffer could merely increase the
time required for independent capture/playback clocks to drift to an xrun.

### 128-frame period

Using the same master-branch source:

1. HexCaster started and initially processed audio.
2. After roughly 10 to 30 seconds, the daemon repeatedly logged:

   ```text
   Playback error: Broken pipe -- recovering
   ```

3. The kernel began logging:

   ```text
   dma dma2chan2: BUG: dma2chan2, IRQ with no descriptors
   ```

4. The kernel then faulted on the poison address `deaddeaddeaddead` with this
   significant call path:

   ```text
   dma_pool_alloc
   axi_desc_get
   dw_axi_dma_set_hw_desc
   dw_axi_dma_chan_prep_cyclic
   snd_dmaengine_pcm_trigger
   dmaengine_pcm_trigger
   soc_pcm_trigger
   snd_pcm_do_start
   snd_pcm_start
   __snd_pcm_lib_xfer
   ```

5. The kernel reported that the fault happened in the context of the
   `hexcaster` process. This identifies the userspace syscall that entered the
   faulty kernel path; it does not by itself indicate userspace memory
   corruption in HexCaster.
6. After the fault, the service could no longer be used reliably and the PCM
   device could appear busy with no userspace owner.
7. A reboot cleared the bad state. The subsequent boot contained no
   `dma2chan2`, kernel-oops, or `deaddead` messages.

## Matching upstream kernel reports

The observed failure is an exact match for the open Raspberry Pi Linux issue:

- [Pi 5 kernel crash in dmaengine ALSA path (dw_axi_dma) during I2S playback
  (PCM512x), raspberrypi/linux#7320](https://github.com/raspberrypi/linux/issues/7320)

That report covers Raspberry Pi 5 systems using PCM512x DAC HATs and includes
the same `IRQ with no descriptors`, `deaddeaddeaddead`, `dma_pool_alloc`,
`dw_axi_dma_chan_prep_cyclic`, and ALSA trigger call chain.

A related open report describes failure to restart the Pi 5 DesignWare I2S DMA
path after ALSA issues a STOP:

- [designware_i2s BCM2712: trigger(STOP) permanently breaks DMA restart,
  raspberrypi/linux#7322](https://github.com/raspberrypi/linux/issues/7322)

Issue #7322 was reported against kernel 6.12.75. Therefore, moving from 6.18
to an arbitrary 6.12 kernel is not a justified workaround. A kernel change
should only be made after identifying and testing a version known not to
contain the fault, with matching kernel image, modules, device trees, and
initramfs.

## HexCaster behavior before the mitigation

This section describes the master-branch implementation in
`hosts/standalone/alsa_audio_engine.cpp` that produced the failure. See
"Mitigation implemented" above for what replaced it.

The important behavior was:

- `AlsaAudioEngine::openHandle()` opens blocking ALSA capture and playback
  handles and configures a start threshold and availability minimum of one
  period.
- `AlsaAudioEngine::run()` prepares both devices and primes playback before
  entering a synchronous `capture → DSP → playback` loop.
- A capture or playback error calls `AlsaAudioEngine::recoverBoth()`.
- `recoverBoth()` drops both PCM streams, prepares both streams, and primes
  playback again.
- Priming a prepared playback stream causes ALSA to start playback after its
  configured threshold is reached. The failing kernel trace shows the fault
  during this DMA start path.
- `AlsaAudioEngine::stop()` calls `snd_pcm_drop()` on capture from a different
  thread to interrupt a blocking read.
- `AlsaAudioEngine::close()` drops and closes both handles.

The installed service template is
`hosts/standalone/deployment/hexcaster.service.in`. It specified
`Restart=on-failure`; it now ships `Restart=no`. Automatic process restart is
unsafe during this investigation because repeated I2S STOP/START cycles can
exercise the affected kernel path after an xrun.

## Failure chain

This is the sequence the mitigation breaks: with the playback stream
free-running, the first step no longer produces `-EPIPE` and the recovery box
below is never entered.

```text
128-frame operation
        |
        v
initial playback xrun (-EPIPE)
        |
        v
HexCaster recoverBoth()
  drop capture + playback
  prepare capture + playback
  prime/restart playback
        |
        v
RP1 DesignWare DMA restart path
        |
        v
IRQ with no descriptors / non-idle DMA
        |
        v
kernel oops in dma_pool_alloc
        |
        v
corrupted ALSA/DMA state until reboot
```

Two problems must therefore be treated separately:

1. **Why the first playback xrun occurs at 128 frames.**
2. **Why recovery from that xrun crashes the kernel.**

The kernel trace and upstream report answer the second question. They do not
yet answer the first.

## Current hypotheses for the initial xrun

### Independent hardware clocks

The iRig USB capture device and HiFiBerry I2S playback device do not share a
hardware clock. Both nominally run at 48 kHz, but their actual rates can differ
by tens or hundreds of parts per million. The current synchronous loop always
reads and writes the same number of frames. With no clock-domain buffer or
adaptive sample-rate conversion, one finite ALSA buffer must eventually empty
or fill.

The observed playback underrun means playback consumed samples faster than the
capture/DSP path supplied them during that run. A 10-to-30-second time to xrun
is plausible for clock drift with only two 128-frame periods, but this remains
a hypothesis until measured.

### Realtime deadline or scheduling miss

A DSP block, scheduler delay, interrupt burst, page fault, thermal event, or
other latency spike could exceed the 128-frame period budget:

```text
128 / 48000 = 2.667 ms
```

At 256 frames the period budget is:

```text
256 / 48000 = 5.333 ms
```

The successful short 256-frame test is consistent with increased scheduling
headroom, but does not distinguish deadline misses from clock drift.

### Combination

Small clock drift may move playback close to the edge of its buffer, after
which an otherwise tolerable scheduling spike causes the first xrun.

## Observations that are not the primary failure

After a clean reboot, two unrelated boot messages remained:

```text
usbhid 3-1:1.3: couldn't find an input interrupt endpoint
raspberrypi-firmware ... Request 0x00030097 returned status 0x80000001
```

The HID message concerns one interface of a composite USB device and is not an
I2S DMA fault. The firmware request is `GET_EEPROM_UPDATE_STATUS`; it has been
described by a Raspberry Pi engineer as not affecting anything significant.
Neither message contains the DMA failure signature documented here.

USB audio descriptor warnings about unusually large mixer volume ranges are
also separate from the RP1 DMA crash. HexCaster should not infer calibration
from those mixer ranges or manipulate them speculatively.

## Safe operating guidance

Until this is resolved:

- Use a 256-frame period as the provisional configuration.
- Do not assume 256 frames is indefinitely safe until it passes a long soak.
- Do not run 128 frames with the current automatic recovery behavior.
- Avoid repeated start/stop/restart cycles after any I2S error.
- Disable automatic systemd restart while intentionally reproducing failures.
- If any `dma2chan2`, `IRQ with no descriptors`, `non-idle`, kernel-oops, or
  `deaddead` message appears, stop the test and reboot.
- Do not judge subsequent ALSA behavior after a kernel oops; the kernel is
  already in an invalid state.
- Do not attempt to repair a post-oops busy device by repeatedly reopening it.

Useful checks after a suspected failure:

```sh
sudo fuser -v /dev/snd/*
grep -R . /proc/asound/card*/pcm*/sub*/status
sudo dmesg | grep -E 'dma2chan2|IRQ with no descriptors|non-idle|deaddead|Internal error|Oops'
```

An empty `fuser` result combined with the kernel-oops signature indicates
kernel/driver state corruption rather than a leaked HexCaster file descriptor.

## Recommended investigation sequence

No performance optimization work should be resumed until the system has a
safe failure mode and the initial xrun is characterized.

1. ~~**Add a diagnostic fail-fast xrun policy.**~~ Done, as
   `--xrun-policy fail-fast`. The default `freewheel` policy goes further: the
   free-running playback stream makes the kernel path unreachable rather than
   merely avoiding it, so audio can keep running while evidence is collected.
   Both policies leave `recoverBoth()` unavailable -- it no longer exists.
2. **Collect processing metrics at 256 frames.** Partly served: `EngineStats`
   reports peak cycle time per 30 s window and the counters. Mean/p95/p99 and
   thermals are not yet recorded.
3. ~~**Soak 256 frames.**~~ Done. 256 frames delays the first xrun rather than
   preventing it: starvations arrive every ~105 s instead of every ~53 s.
4. ~~**Test 128 frames.**~~ Done, and safe: starvations are absorbed with no
   kernel fault. A longer soak is still worth running to confirm stability
   over hours rather than minutes.
5. ~~**Measure clock drift.**~~ Done: approximately 50.6 ppm, playback fast
   relative to capture. See "Hardware result" above.
6. **Design clock-domain handling.** Now the critical path, and confirmed as
   the right fix by the measurement. Planned shape:
   split capture and playback onto separate threads across an SPSC ring, with a
   hand-rolled cubic interpolator whose ratio is servoed from ring fill error.
   The playback stream stays continuously open, which the mitigation already
   guarantees.
7. **Track the kernel issue.** Both upstream issues (#7320, #7322) are open with
   no maintainer response and no fix as of 2026-09-05. Worth adding this
   configuration's data point and the faster repro. Test a new kernel only when
   there is evidence of a relevant fix, retaining a known-bootable kernel and
   matching modules as a rollback option.

### Soak procedure

Use `hosts/standalone/deployment/soak.sh`, which runs the daemon in the
foreground (never under systemd, so `Restart=` cannot resurrect it after a
fault), captures the drift log, and checks the kernel afterwards:

```sh
sudo systemctl stop hexcaster
./soak.sh --model /var/lib/hexcaster/models/default.nam --buffer 256 --minutes 120
./soak.sh --model /var/lib/hexcaster/models/default.nam --buffer 128 --minutes 120
```

It refuses to start if the kernel log already contains DMA faults (the DMA
state is corrupt until a reboot, so any result would be meaningless) or if the
service is still running. It exits non-zero if the kernel faults or if
`playback DMA restarts` is anything but zero; a non-zero restart count means
the unsafe path was entered and the run is invalid regardless of how the audio
sounded.

Play through the rig during the run: silence exercises the DSP but not the
noise gate or the thermals.

The equivalent by hand, if the script is not available:

```sh
sudo dmesg -C
hexcaster --model <model.nam> \
  --input-device hw:CARD=i2,DEV=0 \
  --output-device hw:CARD=sndrpihifiberry,DEV=0 \
  --buffer 128 --xrun-policy freewheel 2>&1 | tee soak-128.log

grep -E 'summary|starved' soak-128.log
sudo dmesg | grep -E 'dma2chan2|IRQ with no descriptors|non-idle|deaddead|Oops'
```

## Success criteria

The issue is not considered resolved until all of the following hold:

- Sustained 128-frame operation produces no xruns.
- Capture/playback clock differences are handled without buffer exhaustion.
- No routine path drops and restarts the HiFiBerry stream.
- Start and stop are reliable on a healthy kernel.
- An audio failure cannot cause a rapid recovery or systemd restart storm.
- Kernel logs remain free of RP1/DesignWare DMA warnings and faults.
- The system survives a long thermal and realtime soak test.

## Unresolved questions

Answered on 2026-09-06: the first xrun is clock drift, not a deadline miss;
256-frame operation starves every ~105 s under sustained use; and the measured
iRig-versus-HiFiBerry difference is approximately 50.6 ppm. See "Hardware
result" above.

Still open:

- Which of the two clocks is off nominal, and does the 50.6 ppm figure hold
  across temperature and across different iRig units? The resampler servo
  handles a varying ratio, but a fixed offset this large is worth attributing.
- Does 128-frame operation stay clean over hours, not just minutes, once the
  resampler removes the periodic starvation?
- Is there a Raspberry Pi kernel release or patch that fixes issues #7320 and
  #7322 for this exact HiFiBerry/PCM512x configuration?
- Can the relevant I2S modules be reloaded safely on this hardware, or is a
  reboot the only reliable recovery after STOP? Module reload is not assumed
  safe without a controlled test.
- What adaptive-resampling implementation offers the best realtime behavior
  and lowest added latency on the Pi 5?

