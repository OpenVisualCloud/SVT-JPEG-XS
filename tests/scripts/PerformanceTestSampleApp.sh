#!/bin/bash
#
# Copyright(c) 2025 Intel Corporation
# SPDX - License - Identifier: BSD - 2 - Clause - Patent



set -eo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Configuration
ENC_APP="$SCRIPT_DIR/../../Bin/Release/SvtJpegxsEncApp"
DEC_APP="$SCRIPT_DIR/../../Bin/Release/SvtJpegxsDecApp"
SAMPLES_DIR="${1:-$SCRIPT_DIR/../../Conformance-tests}"
ASM_LEVEL="${2:-avx512}"
CSV_FILE="$SCRIPT_DIR/svt_app_results.csv"
# Sets NUMA_NODE and NUMA_PHYS_CPUS (one CPU per physical core of that node).
source "$SCRIPT_DIR/perf_numa.sh"
FRAMES=2000

case "$ASM_LEVEL" in
    avx512 | avx2 | sse | c) ;;
    *)
        echo "ERROR: unknown asm level '$ASM_LEVEL' - expected one of: avx512 avx2 sse c" >&2
        exit 1
        ;;
esac
echo "asm level validated ($ASM_LEVEL)"

# Print the libSvtJpegxs each app loads, so the log shows the run measures the tested build. When
# the RUNPATH baked in at build time does not exist on this host, the loader silently picks up any
# other copy installed there (e.g. /usr/local/lib) instead.
for app in "$ENC_APP" "$DEC_APP"; do
    echo "$(basename "$app") loads: $(ldd "$app" 2>&1 | grep -io 'libSvtJpegxs.*' || echo 'libSvtJpegxs not found')"
done

# Baselines in MATRIX below are calibrated for avx512 and avx2 (written as "avx512/avx2" in each
# baseline column) - the two tiers this script enforces a regression threshold against. sse/c have
# no calibrated baseline, so they are measured and reported (Status=INFO) but never fail the script.
ENFORCE=0
case "$ASM_LEVEL" in
    avx512 | avx2) ENFORCE=1 ;;
esac
REGRESSION_THRESHOLD_PCT=5  # max % FPS drop vs. baseline before failing
SCRIPT_FAILED=0             # set by check_result() on any failure

# Pin the CPU frequency governor to 'performance' for this run and restore it on exit; see
# perf_governor.sh for why this needs a refcount instead of a plain save/restore.
source "$SCRIPT_DIR/perf_governor.sh"
acquire_performance_governor
echo "governor acquired"
# Installed right after acquiring, not after the ramdisk mount below: a failed mkdir/mount under
# set -e would otherwise exit with no trap installed yet, leaking the governor pin and refcount.
# $RAMDISK_MOUNT is empty until assigned below - harmless, the guarded umount/rmdir just no-op.
trap 'release_performance_governor; sudo umount "$RAMDISK_MOUNT" 2>/dev/null || sudo umount -l "$RAMDISK_MOUNT" 2>/dev/null; sudo rmdir "$RAMDISK_MOUNT" 2>/dev/null' EXIT

# Use a dedicated tmpfs mount instead of a directory under the shared /dev/shm. /dev/shm is
# machine-wide on this self-hosted runner - something on the host has been deleting this
# script's files out from under it mid-run (confirmed externally: an inotifywait watch on
# /dev/shm during a CI run showed no delete/unmount event at all, ruling out this script and
# every cron/timer/systemd unit checked so far, yet the files were still gone). A mount this
# script creates itself, at a path nothing else on the host has any reason to know about, sidesteps
# whatever that is instead of chasing it further. mount/umount need root; 'gta' - the account
# Actions job steps actually run as - has confirmed passwordless sudo on this fleet.
RAMDISK_MOUNT="/mnt/svt_jpegxs_perf_ramdisk_$$_${RANDOM}${RANDOM}"

# Unmount+remove ramdisk mountpoints abandoned by a previously killed run (its own EXIT trap
# never got to fire). Age-gated on the mountpoint directory's mtime (untouched since creation),
# not unmounted unconditionally, so a live concurrent run's own mount is never touched.
while read -r stale_mount; do
    [ -d "$stale_mount" ] || continue
    if [ -n "$(find "$stale_mount" -maxdepth 0 -mmin +180)" ]; then
        sudo umount "$stale_mount" 2>/dev/null || true
        sudo rmdir "$stale_mount" 2>/dev/null || true
    fi
done < <(mount | awk '$3 ~ /^\/mnt\/svt_jpegxs_perf_ramdisk_/ {print $3}') || true
echo "stale mount cleanup done"

# 3G: RAMDISK_YUV/RAMDISK_JXS are fixed paths overwritten every iteration (not accumulated), and
# each iteration's own files are removed once no longer needed (see the loop below) - so the real
# peak is one row's worth: the largest MATRIX row (yuva444p8, bpp=5.0) needs ~2.4 GiB for the JXS
# bitstream (2000 frames * 1920*1080*5/8 bytes) plus the raw YUV input and synth files - this
# leaves only modest headroom, so don't shrink further than this.
sudo mkdir -p "$RAMDISK_MOUNT"
# mpol=bind pins tmpfs pages to $NUMA_NODE regardless of which process writes them: the input
# YUV is populated by an unbound cp, so without this it could land on a remote node and the
# numactl-bound encoder would read it across the interconnect.
sudo mount -t tmpfs -o size=3G,mode=1777,mpol=bind:"$NUMA_NODE" tmpfs "$RAMDISK_MOUNT"
echo "ramdisk mounted at $RAMDISK_MOUNT"

RUN_DIR="$RAMDISK_MOUNT"

RAMDISK_YUV=$(mktemp --suffix=.yuv "$RUN_DIR/test_stream_XXXXXX")
RAMDISK_JXS=$(mktemp --suffix=.jxs "$RUN_DIR/test_stream_XXXXXX")

SYNTH_YUVA422="$(mktemp --suffix=.yuv "$RUN_DIR/synth_yuva422_XXXXXX")"
SYNTH_YUVA444="$(mktemp --suffix=.yuv "$RUN_DIR/synth_yuva444_XXXXXX")"
SYNTH_YUV444="$(mktemp --suffix=.yuv "$RUN_DIR/synth_yuv444_XXXXXX")"
SYNTH_V210="$(mktemp --suffix=.v210 "$RUN_DIR/synth_v210_XXXXXX")"
echo "mktemp scratch files created on ramdisk"

# No real 4-component (alpha) sample YUV exists in $SAMPLES_DIR. Synthesize small multi-frame
# yuva422/yuva444/yuv444 raw files on the fly from the real touchdown 8bit 422 sample (same technique
# as tests/scripts/EncoderTest.sh) - the app rewinds/loops the input file to satisfy -n $FRAMES, so a
# short synthesized file is enough. Real Y/Cb/Cr planes kept as-is, alpha/extra planes are Y duplicates.
# yuv444 (3-component, unsubsampled) is 3 Y-plane copies with no alpha - the shape --color-transform
# (encoder-side reversible colour transform, Cpih=1) requires; the RCT rows encode it as rgb.
#
# Use dd with iflag=skip_bytes,count_bytes instead of tail|head: dd seeks directly without a pipe so
# there is no SIGPIPE, and any write failure (e.g. ENOSPC) propagates as a non-zero exit code that
# is not masked by set -o pipefail.
SYNTH_SRC="$SAMPLES_DIR/encoder_tests/touchdown_1080p_yuv422p_8_bit_60_frames.yuv"
if [ -f "$SYNTH_SRC" ]; then
    SYNTH_FRAMES=5
    SYNTH_Y_SIZE=$((1920 * 1080))
    SYNTH_C_SIZE=$((1920 * 1080 / 2))
    SYNTH_422_FRAME_SIZE=$((SYNTH_Y_SIZE + 2 * SYNTH_C_SIZE))
    for ((f = 0; f < SYNTH_FRAMES; f++)); do
        off=$((f * SYNTH_422_FRAME_SIZE))
        dd if="$SYNTH_SRC" iflag=skip_bytes,count_bytes skip="$off" count="$SYNTH_422_FRAME_SIZE" status=none >> "$SYNTH_YUVA422"
        dd if="$SYNTH_SRC" iflag=skip_bytes,count_bytes skip="$off" count="$SYNTH_Y_SIZE" status=none >> "$SYNTH_YUVA422"
        for ((p = 0; p < 4; p++)); do
            dd if="$SYNTH_SRC" iflag=skip_bytes,count_bytes skip="$off" count="$SYNTH_Y_SIZE" status=none >> "$SYNTH_YUVA444"
        done
        for ((p = 0; p < 3; p++)); do
            dd if="$SYNTH_SRC" iflag=skip_bytes,count_bytes skip="$off" count="$SYNTH_Y_SIZE" status=none >> "$SYNTH_YUV444"
        done
    done
    if [ ! -s "$SYNTH_YUVA422" ] || [ ! -s "$SYNTH_YUVA444" ] || [ ! -s "$SYNTH_YUV444" ]; then
        echo "ERROR: synthesis of YUVA input files failed — check ramdisk space: $(df -h "$RUN_DIR" | awk 'NR==2')"
        exit 1
    fi
fi
echo "synth YUVA files ready"

# No pre-baked V210 (packed 10-bit 4:2:2) sample exists in $SAMPLES_DIR. Synthesize a 5-frame
# bit-exact V210 input on the ramdisk from touchdown 10-bit 4:2:2 (~27 MiB) via lossless encode
# and V210 decode; the app rewinds/loops it to satisfy -n $FRAMES.
SYNTH_V210_SRC="$SAMPLES_DIR/encoder_tests/touchdown_1080p_yuv422p_10_bit_le_60_frames.yuv"
if [ -f "$SYNTH_V210_SRC" ]; then
    SYNTH_V210_JXS="$(mktemp --suffix=.jxs "$RUN_DIR/synth_v210_prep_XXXXXX")"
    "$ENC_APP" -i "$SYNTH_V210_SRC" -w 1920 -h 1080 --input-depth 10 --colour-format yuv422 \
        --bpp 3 --rc 0 --lossless 1 -n 5 --lp 8 --asm "$ASM_LEVEL" -b "$SYNTH_V210_JXS" >/dev/null 2>&1
    "$DEC_APP" -i "$SYNTH_V210_JXS" -o "$SYNTH_V210" --output-format v210 --lp 8 --asm "$ASM_LEVEL" >/dev/null 2>&1
    rm -f "$SYNTH_V210_JXS"
    if [ ! -s "$SYNTH_V210" ]; then
        echo "ERROR: synthesis of V210 input file failed — check ramdisk space: $(df -h "$RUN_DIR" | awk 'NR==2')"
        exit 1
    fi
fi
echo "synth V210 file ready"

# Ensure the CSV header matches the current schema. TestCase is the matching MATRIX line below.
# A stale header left over from before AsmLevel existed would otherwise get new rows appended
# under it with a mismatched column count, so rewrite the file whenever the header differs too.
CSV_HEADER="Operation,TestCase,AsmLevel,Command,Result_FPS,Target_FPS,Percent_Of_Target,Status"
if [ ! -f "$CSV_FILE" ] || [ "$(head -n 1 "$CSV_FILE")" != "$CSV_HEADER" ]; then
    echo "$CSV_HEADER" > "$CSV_FILE"
fi
echo "CSV ready, entering test matrix loop"

# Matrix: Name|Width|Height|BitDepth|Format|Framerate|BPP|Threads|SourceFile|Baseline_Enc_FPS(avx512/avx2)|Baseline_Dec_FPS(avx512/avx2)|ExtraEncArgs(optional)|ExtraDecArgs(optional)|FramesOverride(optional)
# Each baseline column holds either "avx512/avx2" or a single "avx512" value (in which case avx2
# resolves to N/A until calibrated).
# SourceFile "SYNTH:yuva422"/"SYNTH:yuva444"/"SYNTH:yuv444"/"SYNTH:v210" is a sentinel meaning "use
# the on-the-fly synthesized file above", since no real fixture exists in $SAMPLES_DIR.
# FramesOverride, when set, replaces the global $FRAMES for that row's -n arg - needed by rows
# whose per-frame output size can be much larger than the lossy CBR rows (e.g. lossless), where
# running the full $FRAMES would blow the ramdisk tmpfs budget below.
MATRIX=(
    # 1080p yuva422 (4:2:2:4) 8-bit - 4.0 BPP Thread Scaling. Baselines calibrated from the
    # CI runner's own measurements (dev-sandbox numbers were faster/slower than this host).
    "1080p60_yuva422p8|1920|1080|8|yuva422|60|4.0|1|SYNTH:yuva422|144/105|253/138"
    "1080p60_yuva422p8|1920|1080|8|yuva422|60|4.0|8|SYNTH:yuva422|827/609|1306/740"

    # 1080p rgba/yuva444 (4:4:4:4) 8-bit - 5.0 BPP Thread Scaling.
    "1080p60_yuva444p8|1920|1080|8|rgba|60|5.0|1|SYNTH:yuva444|116/84|191/107"
    "1080p60_yuva444p8|1920|1080|8|rgba|60|5.0|8|SYNTH:yuva444|663/485|969/566"

    # 1080p 422p 10-bit - 1.5 BPP Thread Scaling
    "1080p60_422p10|1920|1080|10|yuv422|60|1.5|1|encoder_tests/touchdown_1080p_yuv422p_10_bit_le_60_frames.yuv|230/168|396/247"
    "1080p60_422p10|1920|1080|10|yuv422|60|1.5|8|encoder_tests/touchdown_1080p_yuv422p_10_bit_le_60_frames.yuv|847/865|1967/1284"

    # 1080p 422p 10-bit - 3.0 BPP Thread Scaling
    "1080p60_422p10|1920|1080|10|yuv422|60|3.0|1|encoder_tests/touchdown_1080p_yuv422p_10_bit_le_60_frames.yuv|205/154|359/207"
    "1080p60_422p10|1920|1080|10|yuv422|60|3.0|8|encoder_tests/touchdown_1080p_yuv422p_10_bit_le_60_frames.yuv|846/846|1808/1098"

    # 1080p 420p 10-bit - 1.5 BPP Thread Scaling
    "1080p60_420p10|1920|1080|10|yuv420|60|1.5|1|encoder_tests/touchdown_1080p_yuv420p_10_bit_le_60_frames.yuv|265/197|443/263"
    "1080p60_420p10|1920|1080|10|yuv420|60|1.5|8|encoder_tests/touchdown_1080p_yuv420p_10_bit_le_60_frames.yuv|1072/1118|2320/1408"

    # 1080p 420p 10-bit - 3.0 BPP Thread Scaling
    "1080p60_420p10|1920|1080|10|yuv420|60|3.0|1|encoder_tests/touchdown_1080p_yuv420p_10_bit_le_60_frames.yuv|234/177|396/222"
    "1080p60_420p10|1920|1080|10|yuv420|60|3.0|8|encoder_tests/touchdown_1080p_yuv420p_10_bit_le_60_frames.yuv|1112/1027|2099/1214"

    # 1080p 422p 8-bit - 1.5 BPP Thread Scaling
    "1080p60_422p8|1920|1080|8|yuv422|60|1.5|1|encoder_tests/touchdown_1080p_yuv422p_8_bit_60_frames.yuv|241/172|432/253"
    "1080p60_422p8|1920|1080|8|yuv422|60|1.5|8|encoder_tests/touchdown_1080p_yuv422p_8_bit_60_frames.yuv|1382/1001|2260/1347"

    # 1080p 422p 8-bit - 3.0 BPP Thread Scaling
    "1080p60_422p8|1920|1080|8|yuv422|60|3.0|1|encoder_tests/touchdown_1080p_yuv422p_8_bit_60_frames.yuv|214/157|385/212"
    "1080p60_422p8|1920|1080|8|yuv422|60|3.0|8|encoder_tests/touchdown_1080p_yuv422p_8_bit_60_frames.yuv|1230/913|2030/1140"

    # 1080p 422p 10-bit - 3.0 BPP - MSB-aligned input/output.
    "1080p60_422p10_msb|1920|1080|10|yuv422|60|3.0|8|encoder_tests/touchdown_1080p_yuv422p_10_bit_le_60_frames.yuv|832/857|1702/994|--input-msb-aligned 1|--output-msb-aligned 1"

    # 1080p planar RGB (3-component, unsubsampled) 8-bit - 4.0 BPP Thread Scaling, encoder-side
    # reversible colour transform enabled (--color-transform 1, RCT, Cpih=1). Requires
    # --colour-format rgb and --profile latency (already the default). The decoder
    # applies the inverse RCT per precinct in the --lp slice workers, so decode scales with
    # threads like non-RCT decode.
    "1080p60_rgb8_rct|1920|1080|8|rgb|60|4.0|1|SYNTH:yuv444|186/137|366/209|--color-transform 1 --profile latency"
    "1080p60_rgb8_rct|1920|1080|8|rgb|60|4.0|8|SYNTH:yuv444|1053/785|1789/1040|--color-transform 1 --profile latency"

    # 1080p 422p 10-bit true lossless (--lossless 1, Fq=0) Thread Scaling. --bpp is passed but
    # ignored by the encoder in this mode (kept only for CSV-column consistency with the other
    # 422p10 rows above); --rc 0 --lossless 1 is the idiom used elsewhere in this repo
    # (EncoderTest.sh/DecoderConformanceTest.sh/DecoderMultiFramesTest.sh) to enable it. Decode
    # needs no extra flag - it auto-detects Fq=0 from the bitstream header.
    # FramesOverride=200: lossless's worst-case output is ~2 bytes/sample (Fq=0 removes the usual
    # compression right-shift), ~8.9 MiB/frame for this shape - at the global FRAMES=2000 that is
    # ~17.8 GiB, far past the 3G ramdisk. At 200 frames the worst case is ~1.74 GiB, under the
    # 2.4 GiB peak already tolerated for the yuva444p8 (bpp=5.0) row above, so the ramdisk does
    # not need to grow.
    # Baselines calibrated on the CI runner (jpeg-runner-1).
    "1080p60_422p10_lossless|1920|1080|10|yuv422|60|3.0|1|encoder_tests/touchdown_1080p_yuv422p_10_bit_le_60_frames.yuv|211/153|311/182|--rc 0 --lossless 1||200"
    "1080p60_422p10_lossless|1920|1080|10|yuv422|60|3.0|8|encoder_tests/touchdown_1080p_yuv422p_10_bit_le_60_frames.yuv|769/763|1527/962|--rc 0 --lossless 1||200"

    # 1080p V210 (packed 10-bit 4:2:2) - 3.0 BPP Thread Scaling: exercises V210 unpack on encode
    # and fused/packed V210 output on decode.
    # Baselines calibrated on the CI runner (jpeg-runner-1, median of 5 runs).
    "1080p60_422p10_v210|1920|1080|10|v210|60|3.0|1|SYNTH:v210|178/139|363/202||--output-format v210"
    "1080p60_422p10_v210|1920|1080|10|v210|60|3.0|8|SYNTH:v210|1017/803|1830/1043||--output-format v210"

    # 1080p 422p 10-bit - 3.0 BPP with sign sub-packet coding (Fs=1, --coding-signs 2): exercises
    # sign-aware rate control/packing on encode and unpack_sign (AVX2+BMI2 PDEP / AVX-512BW) on decode.
    # Baselines calibrated on the CI runner (jpeg-runner-1, median of 5 runs).
    "1080p60_422p10_signs|1920|1080|10|yuv422|60|3.0|1|encoder_tests/touchdown_1080p_yuv422p_10_bit_le_60_frames.yuv|147/109|288/178|--coding-signs 2"
    "1080p60_422p10_signs|1920|1080|10|yuv422|60|3.0|8|encoder_tests/touchdown_1080p_yuv422p_10_bit_le_60_frames.yuv|843/633|1495/953|--coding-signs 2"
)

# run_measured cmd...: single run, prints parsed FPS (empty if unparseable or if the command
# exited non-zero - EncApp/DecApp now abort on a write/close error, sometimes *after* already
# printing a valid "average fps" line, so a non-zero exit must blank FPS even then).
# This function must never itself return non-zero: every assignment/statement below is guarded
# (&&/|| or unconditional) because the script runs under `set -eo pipefail`, and a bare failing
# command in `enc_fps=$(run_measured ...)` position would abort the whole matrix loop instead of
# letting check_result report a normal FAIL and continue to the next test case.
function run_measured() {
    local output fps exit_code
    output=$("$@" 2>&1) && exit_code=0 || exit_code=$?
    fps=$(echo "$output" | grep -oE 'average [0-9]+\.[0-9]+\[fps\]' | awk '{print $2}' | tr -d '[fps]' | tail -1) || true

    if [ "$exit_code" -ne 0 ]; then
        # Surface the app's own diagnostics (now including strerror(errno) on I/O failures)
        # that would otherwise be captured into $output above and silently discarded.
        echo "$output" >&2
        fps=""
    fi

    echo "$fps"
}

# select_baseline spec asm_level: extracts the baseline for asm_level from "avx512/avx2" (or a
# single "avx512" value, where avx2 returns "N/A" until calibrated).
function select_baseline() {
    local spec="$1" asm="$2"
    case "$asm" in
        avx512) echo "${spec%%/*}" ;;
        avx2)
            if [[ "$spec" == */* ]]; then
                echo "${spec#*/}"
            else
                echo "N/A"
            fi
            ;;
        *) echo "${spec%%/*}" ;; # sse/c: informational only (ENFORCE=0)
    esac
}

# check_result label fps baseline_fps [enforce=1]: sets $STATUS/$PERCENT; sets SCRIPT_FAILED=1
# on failure only when enforce=1 - otherwise STATUS is always INFO and SCRIPT_FAILED is untouched.
function check_result() {
    local label="$1" measured_fps="$2" baseline_fps="$3" enforce="${4:-1}"

    if [ -z "$baseline_fps" ] || [ "$baseline_fps" = "N/A" ]; then
        PERCENT="N/A"
        if [ "$enforce" = "1" ]; then
            STATUS="FAIL"
            SCRIPT_FAILED=1
        else
            STATUS="INFO"
        fi
        echo "${STATUS}: $label -> ${measured_fps:-N/A} FPS - missing baseline FPS target in MATRIX"
        return
    fi

    if [ -z "$measured_fps" ]; then
        PERCENT="N/A"
        if [ "$enforce" = "1" ]; then
            STATUS="FAIL"
            SCRIPT_FAILED=1
        else
            STATUS="INFO"
        fi
        echo "${STATUS}: $label - no FPS measured"
        return
    fi

    local min_allowed
    min_allowed=$(awk -v b="$baseline_fps" -v t="$REGRESSION_THRESHOLD_PCT" 'BEGIN { printf "%.2f", b * (1 - t / 100) }')
    PERCENT=$(awk -v f="$measured_fps" -v b="$baseline_fps" 'BEGIN { printf "%.1f", (f / b) * 100 }')

    # Not the enforced tier: always INFO, regardless of whether the measurement happens to
    # clear the avx512-calibrated threshold - there is no real pass/fail criterion for this
    # tier, only a number to compare by eye. Checked first so nothing below can ever produce
    # PASS/FAIL for a non-enforced tier, matching the closing summary's "results above are
    # informational only" claim in every case, not just some.
    if [ "$enforce" != "1" ]; then
        STATUS="INFO"
        echo "INFO: $label -> $measured_fps FPS (baseline=$baseline_fps FPS, ${PERCENT}% of target, not enforced for this tier)"
        return
    fi

    if awk -v f="$measured_fps" -v m="$min_allowed" 'BEGIN { exit !(f >= m) }'; then
        STATUS="PASS"
        echo "SUCCESS: $label -> $measured_fps FPS (baseline=$baseline_fps FPS, ${PERCENT}% of target)"
    else
        STATUS="FAIL"
        SCRIPT_FAILED=1
        echo "FAIL (REGRESSION): $label -> $measured_fps FPS, below allowed min $min_allowed FPS (baseline=$baseline_fps FPS, ${PERCENT}% of target, -${REGRESSION_THRESHOLD_PCT}% threshold)"
    fi
}

MATRIX_TOTAL=${#MATRIX[@]}
MATRIX_INDEX=0
for test_case in "${MATRIX[@]}"; do
    MATRIX_INDEX=$((MATRIX_INDEX + 1))
    IFS='|' read -r name w h depth fmt framerate bpp threads file baseline_enc_spec baseline_dec_spec extra_enc_args extra_dec_args frames_override <<< "$test_case"
    baseline_enc_fps=$(select_baseline "$baseline_enc_spec" "$ASM_LEVEL")
    baseline_dec_fps=$(select_baseline "$baseline_dec_spec" "$ASM_LEVEL")
    frames="${frames_override:-$FRAMES}"
    echo "$MATRIX_INDEX/$MATRIX_TOTAL:"

    case "$file" in
        SYNTH:yuva422) source_path="$SYNTH_YUVA422" ;;
        SYNTH:yuva444) source_path="$SYNTH_YUVA444" ;;
        SYNTH:yuv444) source_path="$SYNTH_YUV444" ;;
        SYNTH:v210) source_path="$SYNTH_V210" ;;
        *) source_path="$SAMPLES_DIR/$file" ;;
    esac

    if [ ! -s "$source_path" ]; then
        echo "ERROR: File $source_path not found or empty!"
        SCRIPT_FAILED=1
        echo "ENCODE,$test_case,$ASM_LEVEL,N/A,N/A,N/A,N/A,FAIL" >> "$CSV_FILE"
        echo "DECODE,$test_case,$ASM_LEVEL,N/A,N/A,N/A,N/A,FAIL" >> "$CSV_FILE"
        continue
    fi
    cp -f "$source_path" "$RAMDISK_YUV"

    # --- Encode ---
    echo "Encoding: $name (bpp=$bpp, threads=$threads, asm=$ASM_LEVEL)"
    enc_cmd_arr=(numactl --physcpubind=$NUMA_PHYS_CPUS --membind=$NUMA_NODE \
        "$ENC_APP" -i "$RAMDISK_YUV" -b "$RAMDISK_JXS" -w "$w" -h "$h" \
        --input-depth "$depth" --colour-format "$fmt" --bpp "$bpp" -n "$frames" --lp "$threads" --asm "$ASM_LEVEL" $extra_enc_args)
    enc_cmd=$(printf '%q ' "${enc_cmd_arr[@]}")
    enc_fps=$(run_measured "${enc_cmd_arr[@]}")

    check_result "ENCODE $name (bpp=$bpp, threads=$threads, asm=$ASM_LEVEL)" "$enc_fps" "$baseline_enc_fps" "$ENFORCE"
    echo "ENCODE,$test_case,$ASM_LEVEL,\"$enc_cmd\",${enc_fps:-N/A},${baseline_enc_fps:-N/A},$PERCENT,$STATUS" >> "$CSV_FILE"

    # --- Decode ---
    if [ ! -s "$RAMDISK_JXS" ]; then
        echo "ERROR: No bitstream produced by encode step, skipping decode. ramdisk: $(df -h "$RUN_DIR" | awk 'NR==2')"
        [ "$ENFORCE" = "1" ] && SCRIPT_FAILED=1
        echo "DECODE,$test_case,$ASM_LEVEL,N/A,N/A,N/A,N/A,FAIL" >> "$CSV_FILE"
        rm -f "$RAMDISK_YUV" "$RAMDISK_JXS"
        continue
    fi

    echo "Decoding: $name (bpp=$bpp, threads=$threads, asm=$ASM_LEVEL)"
    dec_cmd_arr=(numactl --physcpubind=$NUMA_PHYS_CPUS --membind=$NUMA_NODE \
        "$DEC_APP" -i "$RAMDISK_JXS" -o /dev/null -n "$frames" --lp "$threads" --asm "$ASM_LEVEL" $extra_dec_args)
    dec_cmd=$(printf '%q ' "${dec_cmd_arr[@]}")
    dec_fps=$(run_measured "${dec_cmd_arr[@]}")

    check_result "DECODE $name (bpp=$bpp, threads=$threads, asm=$ASM_LEVEL)" "$dec_fps" "$baseline_dec_fps" "$ENFORCE"
    echo "DECODE,$test_case,$ASM_LEVEL,\"$dec_cmd\",${dec_fps:-N/A},${baseline_dec_fps:-N/A},$PERCENT,$STATUS" >> "$CSV_FILE"

    rm -f "$RAMDISK_YUV" "$RAMDISK_JXS"
done

if [ "$SCRIPT_FAILED" -eq 1 ]; then
    echo ""
    echo "One or more performance tests regressed by more than ${REGRESSION_THRESHOLD_PCT}% vs. baseline (or failed to run) - see FAIL lines above."
    exit 1
fi

echo ""
if [ "$ENFORCE" = "1" ]; then
    echo "All performance tests passed within the ${REGRESSION_THRESHOLD_PCT}% regression threshold."
else
    echo "asm=$ASM_LEVEL has no calibrated baseline - results above are informational only (Status=INFO), not a pass/fail gate."
fi
