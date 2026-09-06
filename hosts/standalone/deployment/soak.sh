#!/usr/bin/env bash
# Soak-test the ALSA engine and collect the numbers the Pi 5 I2S DMA
# investigation needs. See docs/PI5_I2S_DMA_FAILURE.md.
#
# Runs HexCaster in the foreground (never via systemd, so Restart= cannot
# resurrect it), captures the drift log, and reports afterwards whether the
# kernel DMA path was touched.
#
# Usage:
#   ./soak.sh --model <path.nam> [--buffer 128] [--minutes 60] [options]
#
# Any unrecognised option is passed through to the hexcaster binary.

set -uo pipefail

BUFFER=256
MINUTES=60
POLICY=freewheel
MODEL=
BIN=${HEXCASTER_BIN:-hexcaster}
INPUT=${HEXCASTER_INPUT:-hw:CARD=i2,DEV=0}
OUTPUT=${HEXCASTER_OUTPUT:-hw:CARD=sndrpihifiberry,DEV=0}
EXTRA=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --model)         MODEL=$2;   shift 2 ;;
        --buffer)        BUFFER=$2;  shift 2 ;;
        --minutes)       MINUTES=$2; shift 2 ;;
        --xrun-policy)   POLICY=$2;  shift 2 ;;
        --input-device)  INPUT=$2;   shift 2 ;;
        --output-device) OUTPUT=$2;  shift 2 ;;
        -h|--help)
            sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *) EXTRA+=("$1"); shift ;;
    esac
done

if [[ -z $MODEL ]]; then
    echo "error: --model <path.nam> is required" >&2
    exit 2
fi
if [[ ! -r $MODEL ]]; then
    echo "error: cannot read model '$MODEL'" >&2
    exit 2
fi
if ! command -v "$BIN" >/dev/null 2>&1 && [[ ! -x $BIN ]]; then
    echo "error: hexcaster binary '$BIN' not found (set HEXCASTER_BIN)" >&2
    exit 2
fi

# A binary predating the mitigation rejects --xrun-policy and exits instantly,
# which otherwise looks like a completed run with an empty log.
if ! "$BIN" --help 2>&1 | grep -q -- '--xrun-policy'; then
    echo "error: '$BIN' predates the xrun-policy mitigation." >&2
    echo "       Rebuild from the pi5-i2s-dma-mitigation branch, or point" >&2
    echo "       HEXCASTER_BIN at the new build." >&2
    exit 2
fi

STAMP=$(date +%Y%m%d-%H%M%S)
LOG="soak-${BUFFER}f-${POLICY}-${STAMP}.log"

# A prior fault leaves the DMA engine wedged; results after that are noise.
if sudo dmesg | grep -qE 'dma2chan2|IRQ with no descriptors|deaddead'; then
    echo "REFUSING TO RUN: the kernel log already contains DMA fault messages."
    echo "The DMA state is corrupt. Reboot before testing:  sudo reboot"
    exit 1
fi

# systemd would restart the daemon after a fault and re-run the I2S start path.
if systemctl is-active --quiet hexcaster 2>/dev/null; then
    echo "REFUSING TO RUN: the hexcaster service is active."
    echo "Stop it first:  sudo systemctl stop hexcaster"
    exit 1
fi

echo "=============================================================="
echo " HexCaster soak"
echo "   buffer:   ${BUFFER} frames"
echo "   policy:   ${POLICY}"
echo "   duration: ${MINUTES} min"
echo "   log:      ${LOG}"
echo "=============================================================="
echo
echo "Play through the rig during the run. Silence exercises the DSP but not"
echo "the thermals or the gate, so a realistic soak needs real playing."
echo
echo "Stop early with Ctrl+C; the summary still prints."
echo

sudo dmesg -C

# SIGINT reaches hexcaster directly, which shuts down cleanly and prints the
# drift summary, so no extra signal plumbing is needed here.
timeout --foreground --signal=INT "${MINUTES}m" \
    "$BIN" \
        --model "$MODEL" \
        --input-device "$INPUT" \
        --output-device "$OUTPUT" \
        --buffer "$BUFFER" \
        --xrun-policy "$POLICY" \
        "${EXTRA[@]}" 2>&1 | tee "$LOG"

STATUS=${PIPESTATUS[0]}

echo
echo "=============================================================="
echo " Results"
echo "=============================================================="

case $STATUS in
    0|124|130) ;;  # clean exit, duration reached, or Ctrl+C
    *) echo "NOTE: hexcaster exited with status ${STATUS} (see log)." ;;
esac

echo
echo "--- Drift and xrun summary ---"
grep -E '^\[drift\] summary' "$LOG" || echo "(no summary; the run ended early)"

echo
echo "--- Last drift estimate ---"
grep -E '^\[drift\] drift=' "$LOG" | tail -3 || echo "(none recorded)"

echo
echo "--- Kernel DMA check ---"
DMESG_HITS=$(sudo dmesg | grep -E 'dma2chan2|IRQ with no descriptors|non-idle|deaddead|Internal error|Oops' || true)

VERDICT=0

if [[ -n $DMESG_HITS ]]; then
    echo "*** KERNEL DMA FAULT DETECTED ***"
    echo "$DMESG_HITS"
    echo
    echo "The mitigation did not hold. Save ${LOG}, then reboot:  sudo reboot"
    echo "Do not judge any further ALSA behaviour until after the reboot."
    VERDICT=1
else
    echo "clean -- no RP1/DesignWare DMA warnings or faults"
fi

RESTARTS=$(grep -oE 'playback DMA restarts=[0-9]+' "$LOG" | tail -1 | cut -d= -f2)
if [[ -n ${RESTARTS:-} && $RESTARTS != 0 ]]; then
    echo "*** playback DMA restarts=${RESTARTS} -- the unsafe path was entered ***"
    VERDICT=1
fi

echo
if [[ $VERDICT -eq 0 ]]; then
    echo "PASS: the playback stream was never restarted and the kernel is clean."
else
    echo "FAIL: see above. Attach ${LOG} to the investigation notes."
fi

echo
echo "Log saved to ${LOG}"
exit $VERDICT
