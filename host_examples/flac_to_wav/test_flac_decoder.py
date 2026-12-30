#!/usr/bin/env python3
"""
FLAC Decoder Test Script
Tests the microFLAC decoder against ffmpeg for bit-perfect output
"""

import argparse
import glob
import os
import re
import sys
import subprocess
import hashlib
import json
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime

# Configuration
SCRIPT_DIR = Path(__file__).resolve().parent
DEFAULT_FLAC_TO_WAV = SCRIPT_DIR / "build" / "flac_to_wav"
TEST_FILES_DIR = SCRIPT_DIR / ".." / ".." / "test" / "flac-test-files"
RESULTS_DIR = SCRIPT_DIR / "test_results"
OGG_FLAC_DIR = RESULTS_DIR / "ogg_flac_files"
DEFAULT_CHUNK_SIZES = [1, 37, 256, 1024]
# Output buffer sizes (interleaved frames) for the partial output tests; "max-1"
# is one frame short of the stream's max block size
DEFAULT_OUTPUT_FRAMES = ["1", "7", "100", "max-1"]

# flac_to_wav options for every native decode. Neither changes the decode of a stream with a
# STREAMINFO block and one format, so every run also takes the uncommon files that need them.
SYNC_SEARCH_LIMIT = 65536
DECODE_FLAGS = f"--split-on-format-change --sync-search-limit {SYNC_SEARCH_LIMIT}"
# Input chunk size combined with a small output buffer in the partial output tests
PARTIAL_COMBO_CHUNK_SIZE = 37
PARTIAL_COMBO_OUTPUT_FRAMES = 7

# Test categories
TEST_CATEGORIES = ["subset", "uncommon", "faulty"]

# The faulty files the decoder rejects, by the number their names start with, and the error
# code of each. It must decode every other file.
FAULTY_REJECTIONS = {"01": -10, "06": -1, "07": -1, "08": -1, "09": -10, "11": -1}

# Worker threads for the per-file tests (--jobs). Threads suffice: each test mostly waits on a
# flac_to_wav or ffmpeg subprocess, and every file writes its own output paths.
JOBS = os.cpu_count() or 1

# What run_command() puts before the stderr of a command that a signal killed
CRASH_MARKER = "Crashed with exit status"

class TestResult:
    def __init__(self, filename, category):
        self.filename = filename
        self.category = category
        self.our_decode_status = None
        self.our_decode_error = None
        self.ffmpeg_decode_status = None
        self.ffmpeg_decode_error = None
        self.comparison_result = None
        self.test_passed = None  # Primary result: based on MD5 verification
        self.pcm_match = None    # Secondary result: ffmpeg comparison
        self.our_md5 = None
        self.ffmpeg_md5 = None
        self.header_md5 = None
        self.md5_match = None

def run_command(cmd, timeout=30):
    """Run a command and return (success, stdout, stderr)"""
    try:
        result = subprocess.run(
            cmd,
            shell=True,
            capture_output=True,
            text=True,
            timeout=timeout
        )
        stderr = result.stderr
        # Killed by a signal: negative, or 128 + the signal's number from the shell
        if result.returncode < 0 or 128 < result.returncode < 160:
            stderr = f"{CRASH_MARKER} {result.returncode}\n{stderr}"
        return result.returncode == 0, result.stdout, stderr
    except subprocess.TimeoutExpired:
        return False, "", "Command timed out"
    except Exception as e:
        return False, "", str(e)

def run_parallel(fn, items, path_of=lambda item: item):
    """fn(item) for each item on JOBS threads, yielding the results in item order. The
    largest input files (path_of(item)) start first, so a big one doesn't run alone last."""
    items = list(items)
    if JOBS <= 1:
        yield from map(fn, items)
        return
    order = sorted(range(len(items)), key=lambda i: -Path(path_of(items[i])).stat().st_size)
    pool = ThreadPoolExecutor(max_workers=JOBS)
    try:
        futures = [None] * len(items)
        for i in order:
            futures[i] = pool.submit(fn, items[i])
        for future in futures:
            yield future.result()
    finally:
        # On Ctrl-C or a failure, drop the queued tasks rather than run them all first
        pool.shutdown(cancel_futures=True)

def extract_pcm_from_wav(wav_file):
    """Extract raw PCM data from WAV file (skip headers)"""
    try:
        with open(wav_file, 'rb') as f:
            # Read first 12 bytes to verify it's a WAV file
            riff = f.read(4)
            if riff != b'RIFF':
                return None

            f.read(4)  # File size
            wave = f.read(4)
            if wave != b'WAVE':
                return None

            # Find the data chunk
            while True:
                chunk_id = f.read(4)
                if not chunk_id:
                    return None

                chunk_size = int.from_bytes(f.read(4), 'little')

                if chunk_id == b'data':
                    # Found data chunk, read PCM data
                    return f.read(chunk_size)
                else:
                    # Skip this chunk and its pad byte (RIFF pads odd chunks)
                    f.seek(chunk_size + chunk_size % 2, 1)
    except Exception as e:
        print(f"Error reading WAV file {wav_file}: {e}")
        return None

def compute_md5(data):
    """Compute MD5 hash of data"""
    if data is None:
        return None
    return hashlib.md5(data).hexdigest()

def get_flac_bit_depth(flac_file):
    """Get the bit depth of a FLAC file using ffprobe"""
    cmd = f'ffprobe -v error -select_streams a:0 -show_entries stream=bits_per_raw_sample -of default=noprint_wrappers=1:nokey=1 "{flac_file}"'
    success, stdout, stderr = run_command(cmd)
    if success and stdout.strip():
        try:
            return int(stdout.strip())
        except ValueError:
            pass
    return None

def get_ffmpeg_codec_for_bit_depth(bit_depth):
    """Get the appropriate ffmpeg codec for a given bit depth"""
    if bit_depth is None:
        return ""  # Let ffmpeg decide
    elif bit_depth <= 8:
        return "-c:a pcm_u8"
    elif bit_depth <= 16:
        return "-c:a pcm_s16le"
    elif bit_depth <= 24:
        return "-c:a pcm_s24le"
    elif bit_depth <= 32:
        return "-c:a pcm_s32le"
    else:
        return ""  # Let ffmpeg decide

# ============================================================================
# Mid-stream format changes
# ============================================================================
# A WAV file holds one format, so flac_to_wav --split-on-format-change writes one file per
# format. ffmpeg resamples/remixes such a stream to its first format, so the reference is
# built per segment instead: the FLAC file is cut at the frames where the format changes
# and ffmpeg decodes each piece on its own (pieces after the first are headerless frames).

FRAME_SAMPLE_RATES = [0, 88200, 176400, 192000, 8000, 16000, 22050, 24000, 32000, 44100,
                      48000, 96000]  # codes 1-11; 0 = STREAMINFO, 12-14 = extra bytes
FRAME_BIT_DEPTHS = [0, 8, 12, None, 16, 20, 24, 32]  # code 0 = STREAMINFO, 3 = reserved


def _crc8(data):
    crc = 0
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xFF if crc & 0x80 else (crc << 1) & 0xFF
    return crc


def _make_crc16_table():
    table = []
    for i in range(256):
        crc = i << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x8005) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
        table.append(crc)
    return table


CRC16_TABLE = _make_crc16_table()


def _parse_frame_format(data, pos, streaminfo):
    """Format (sample_rate, channels, bits_per_sample) of a frame header at pos, or None if
    pos is not a valid frame header. Fields coded as "see STREAMINFO" take the STREAMINFO
    block's values (streaminfo), whatever format earlier frames changed to."""
    if pos + 6 > len(data) or data[pos] != 0xFF or (data[pos + 1] & 0xFE) != 0xF8:
        return None
    bs_code, sr_code = data[pos + 2] >> 4, data[pos + 2] & 0x0F
    ch_code, bps_code = data[pos + 3] >> 4, (data[pos + 3] >> 1) & 0x07
    if bs_code == 0 or sr_code == 15 or ch_code > 10 or bps_code == 3:
        return None
    first = data[pos + 4]
    if 0x80 <= first < 0xC0 or first == 0xFF:
        return None
    utf8_len = 1
    if first >= 0xC0:
        utf8_len = 0
        while first & (0x80 >> utf8_len):
            utf8_len += 1
    end = pos + 4 + utf8_len
    end += {6: 1, 7: 2}.get(bs_code, 0)
    extra = end
    end += {12: 1, 13: 2, 14: 2}.get(sr_code, 0)
    if end >= len(data) or _crc8(data[pos:end]) != data[end]:
        return None
    if sr_code == 0:
        rate = streaminfo[0]
    elif sr_code < 12:
        rate = FRAME_SAMPLE_RATES[sr_code]
    elif sr_code == 12:
        rate = data[extra] * 1000
    elif sr_code == 13:
        rate = (data[extra] << 8) | data[extra + 1]
    else:
        rate = ((data[extra] << 8) | data[extra + 1]) * 10
    channels = ch_code + 1 if ch_code < 8 else 2
    bps = streaminfo[2] if bps_code == 0 else FRAME_BIT_DEPTHS[bps_code]
    return (rate, channels, bps)


def split_at_format_changes(flac_file, out_dir):
    """Cut a native FLAC file where the frame format changes. Writes one piece per format
    run to out_dir and returns [(piece_path, (rate, channels, bps)), ...]."""
    data = Path(flac_file).read_bytes()
    if data[:4] != b'fLaC':
        return []
    # Metadata blocks: STREAMINFO is first; the frames start after the last block
    pos = 4
    streaminfo = None
    while True:
        header = data[pos:pos + 4]
        length = int.from_bytes(header[1:4], 'big')
        if header[0] & 0x7F == 0:
            si = data[pos + 4:pos + 4 + 34]
            streaminfo = ((si[10] << 12) | (si[11] << 4) | (si[12] >> 4),
                       ((si[12] >> 1) & 0x07) + 1,
                       (((si[12] & 0x01) << 4) | (si[13] >> 4)) + 1)
        pos += 4 + length
        if header[0] & 0x80:
            break

    # Walk frame by frame: the next frame starts at the first valid header after this one
    # where the CRC-16 over this frame's bytes (including its stored CRC) comes out 0
    candidates = [i for i in range(pos, len(data) - 1)
                  if data[i] == 0xFF and (data[i + 1] & 0xFE) == 0xF8]
    cuts = [0]
    fmt = _parse_frame_format(data, pos, streaminfo)
    formats = [fmt]
    start, crc, crc_pos, ci = pos, 0, pos, 0
    while fmt is not None:
        nxt = None
        while ci < len(candidates):
            cand = candidates[ci]
            ci += 1
            if cand <= start:
                continue
            for byte in data[crc_pos:cand]:
                crc = ((crc << 8) & 0xFFFF) ^ CRC16_TABLE[(crc >> 8) ^ byte]
            crc_pos = cand
            if crc == 0:
                nxt_fmt = _parse_frame_format(data, cand, streaminfo)
                if nxt_fmt is not None:
                    nxt = cand
                    break
        if nxt is None:
            break
        if nxt_fmt != fmt:
            cuts.append(nxt)
            formats.append(nxt_fmt)
        start, crc, crc_pos, fmt = nxt, 0, nxt, nxt_fmt
    cuts.append(len(data))

    out_dir.mkdir(parents=True, exist_ok=True)
    pieces = []
    for i, fmt in enumerate(formats):
        piece = out_dir / f"{Path(flac_file).stem}.piece{i}.flac"
        piece.write_bytes(data[cuts[i]:cuts[i + 1]])
        pieces.append((piece, fmt))
    return pieces


def remove_segment_files(output):
    """Delete an earlier run's extra format segments of output (name.1.wav, name.2.wav, ...),
    so a stale one can't pass for this run's"""
    output = Path(output)
    for path in output.parent.glob(f"{glob.escape(output.stem)}.*.wav"):
        if path.stem[len(output.stem) + 1:].isdigit():
            path.unlink(missing_ok=True)


def parse_segment_lines(stdout):
    """flac_to_wav's per-file lines after a format change:
    "Segment <i>: <rate> Hz, <channels> channels, <bps>-bit, <n> samples per channel: <path>"
    Returns [((rate, channels, bps), path), ...], empty for a single-format stream."""
    segments = []
    for line in stdout.splitlines():
        if not line.startswith("Segment "):
            continue
        fields, path = line.split(": ", 1)[1].split(" samples per channel: ", 1)
        rate, channels, bps, _ = [f.split()[0] for f in fields.split(", ")]
        segments.append(((int(rate), int(channels), int(bps.rstrip("-bit"))), Path(path)))
    return segments


def compare_segments_with_ffmpeg(flac_file, segments, work_dir):
    """Compare each of our WAV segments with ffmpeg's decode of the matching piece of the
    file. Returns (passed, message)."""
    pieces = split_at_format_changes(flac_file, work_dir)
    if len(pieces) != len(segments):
        return False, f"FAIL - {len(segments)} segments, but the file has {len(pieces)} formats"
    for i, ((piece, fmt), (seg_fmt, seg_path)) in enumerate(zip(pieces, segments)):
        if fmt != seg_fmt:
            return False, f"FAIL - segment {i} is {seg_fmt}, the file's frames are {fmt}"
        ref = work_dir / f"{piece.stem}.ffmpeg.wav"
        codec = get_ffmpeg_codec_for_bit_depth(fmt[2])
        ok, _, err = run_command(f'ffmpeg -v error -i "{piece}" {codec} -f wav -y "{ref}"')
        if not ok:
            return False, f"FAIL - ffmpeg could not decode segment {i}: {err.strip()[:80]}"
        ours, theirs = extract_pcm_from_wav(seg_path), extract_pcm_from_wav(ref)
        if ours is None or theirs is None or ours != theirs:
            return False, (f"FAIL - segment {i} differs from ffmpeg "
                           f"({len(ours or b'')} vs {len(theirs or b'')} bytes)")
    return True, f"PASS - {len(segments)} format segments each match ffmpeg"


def compare_segments_with_reference(segments, reference_wav):
    """Compare a decode's segments with the same file's earlier decode, segment by segment.
    The decode must have exactly as many segments as the reference: none, or one extra,
    fails. Returns (passed, message), passed None when the reference is missing."""
    if not reference_wav.exists():
        return None, "UNKNOWN - No normal decode reference"
    references = [reference_wav]
    while reference_wav.with_suffix(f".{len(references)}.wav").exists():
        references.append(reference_wav.with_suffix(f".{len(references)}.wav"))
    if len(segments) != len(references):
        return False, (f"FAIL - {len(segments)} format segments, normal decode has "
                       f"{len(references)}")
    for i, ((_, seg_path), ref) in enumerate(zip(segments, references)):
        ours, theirs = extract_pcm_from_wav(seg_path), extract_pcm_from_wav(ref)
        if ours is None or theirs is None:
            return False, f"FAIL - segment {i} or its normal decode is not a readable WAV"
        if ours != theirs:
            return False, f"FAIL - segment {i} differs from normal decode"
    return True, f"PASS - {len(segments)} format segments match normal decode"


def check_md5_across_changes(flac_file, work_dir):
    """The uncommon format-change files carry no MD5. Stamp a copy with the MD5 RFC 9639
    Section 8.2 defines, computed from ffmpeg's decode of each piece (every frame's samples
    at that frame's own channel count and bit depth, signed little-endian, sign-extended to
    whole bytes), and check that flac_to_wav verifies it straight through the changes, and
    rejects it once altered. Expects compare_segments_with_ffmpeg() to have run first.
    Returns an error message, or None when both checks behave."""
    data = Path(flac_file).read_bytes()
    if data[:4] != b'fLaC' or data[4] & 0x7F != 0:
        return "STREAMINFO is not the first metadata block"
    md5 = hashlib.md5()
    for piece, (_, _, bps) in split_at_format_changes(flac_file, work_dir):
        if bps not in (8, 16, 24, 32):
            return f"no MD5 reference for {bps}-bit audio"
        pcm = extract_pcm_from_wav(work_dir / f"{piece.stem}.ffmpeg.wav")
        if pcm is None:
            return f"missing ffmpeg decode of {piece.name}"
        # 1-byte WAV samples are unsigned; the MD5 takes them signed
        md5.update(bytes(b ^ 0x80 for b in pcm) if bps == 8 else pcm)
    digest = md5.digest()

    md5_offset = 8 + 18  # "fLaC", the block header, then the MD5 at STREAMINFO byte 18
    for label, stamp, expected in (("correct", digest, "Result: PASS"),
                                   ("altered", bytes([digest[0] ^ 1]) + digest[1:], "Result: FAIL")):
        stamped = work_dir / f"{Path(flac_file).stem}.md5-{label}.flac"
        stamped.write_bytes(data[:md5_offset] + stamp + data[md5_offset + 16:])
        out = work_dir / f"{Path(flac_file).stem}.md5-{label}.wav"
        remove_segment_files(out)
        ok, stdout, stderr = run_command(
            f'"{FLAC_TO_WAV}" --split-on-format-change "{stamped}" "{out}"')
        if not ok or expected not in stdout:
            return f"{label} MD5 across format changes: expected '{expected}'"
    return None


def starts_with_frame(flac_file):
    """Whether the file's first bytes are a frame sync code, not "fLaC" or other data"""
    head = Path(flac_file).read_bytes()[:2]
    return len(head) == 2 and head[0] == 0xFF and (head[1] & 0xFE) == 0xF8


def is_headerless(flac_file):
    """Whether the file has no "fLaC" marker (and so no STREAMINFO)"""
    return Path(flac_file).read_bytes()[:4] != b"fLaC"


def check_headerless_default(flac_file, reference_wav):
    """Without --sync-search-limit, a headerless stream that starts with a frame must decode
    the same, and one with other data before its first frame must be rejected as invalid
    input (-16). With it, input with no frame at all must still fail. Returns an error
    message, or None when it behaves."""
    out = RESULTS_DIR / "headerless" / f"{Path(flac_file).stem}.nolimit.wav"
    out.parent.mkdir(parents=True, exist_ok=True)
    ok, stdout, stderr = run_command(f'"{FLAC_TO_WAV}" "{flac_file}" "{out}"')
    if starts_with_frame(flac_file):
        if not ok:
            return f"failed without --sync-search-limit: {stderr.strip()[:80]}"
        if extract_pcm_from_wav(out) != extract_pcm_from_wav(reference_wav):
            return "decodes differently without --sync-search-limit"
    elif ok:
        return "decoded without --sync-search-limit despite data before its first frame"
    elif has_crash_report(stdout, stderr) or "Error code: -16" not in stderr + stdout:
        return f"unexpected error without --sync-search-limit: {stderr.strip()[:80]}"

    # Input with no frame that ends within the limit holds no stream: an error, not an empty
    # success (the decoder only asks for more data)
    not_flac = RESULTS_DIR / "headerless" / f"{Path(flac_file).stem}.not_flac.bin"
    not_flac.write_bytes(bytes(range(255)) * 8)  # No 0xFF, so no sync code
    ok, stdout, stderr = run_command(f'"{FLAC_TO_WAV}" {DECODE_FLAGS} "{not_flac}" '
                                     f'"{not_flac.with_suffix(".wav")}"')
    if ok:
        return "flac_to_wav accepted input with no FLAC stream"
    if (has_crash_report(stdout, stderr)
            or "The input ended before a FLAC stream was found" not in stderr):
        return f"unexpected failure on input with no FLAC stream: {(stderr or stdout).strip()[:80]}"
    return None


def ffmpeg_reference(flac_file, category):
    """ffmpeg's decode of a file, as test_single_file() writes it; made if missing"""
    ref = RESULTS_DIR / category / "ffmpeg" / f"{Path(flac_file).stem}.wav"
    if not ref.exists():
        ref.parent.mkdir(parents=True, exist_ok=True)
        codec = get_ffmpeg_codec_for_bit_depth(get_flac_bit_depth(flac_file))
        ok, _, _ = run_command(f'ffmpeg -v error -i "{flac_file}" {codec} -f wav -y "{ref}"')
        if not ok:
            ref.unlink(missing_ok=True)  # A partial file must not become the next run's reference
    return ref


def check_format_change_needs_flag(flac_file, work_dir):
    """Without --split-on-format-change, flac_to_wav must stop and name the flag.
    Returns an error message, or None when it behaves."""
    out = work_dir / f"{Path(flac_file).stem}.noflag.wav"
    ok, stdout, stderr = run_command(f'"{FLAC_TO_WAV}" "{flac_file}" "{out}"')
    if ok:
        return "decoded without --split-on-format-change"
    if "--split-on-format-change" not in stderr:
        return f"unexpected error without the flag: {stderr.strip()[:80]}"
    return None


def extract_md5_from_output(stdout):
    """Extract MD5 signature from decoder output"""
    for line in stdout.splitlines():
        if "MD5 signature:" in line:
            # Extract the hex string after "MD5 signature:"
            md5_str = line.split("MD5 signature:")[1].strip()
            return md5_str
    return None

def extract_md5_verification_from_output(stdout):
    """Extract MD5 verification result from decoder output
    Returns (expected_md5, computed_md5, passed) or (None, None, None) if not found
    """
    expected = None
    computed = None
    passed = None

    lines = stdout.splitlines()
    for i, line in enumerate(lines):
        if "Expected MD5:" in line:
            expected = line.split("Expected MD5:")[1].strip()
        elif "Computed MD5:" in line:
            computed = line.split("Computed MD5:")[1].strip()
        elif "Result: PASS" in line:
            passed = True
        elif "Result: FAIL" in line:
            passed = False
        elif "Status: SKIPPED" in line:
            # MD5 not available in file
            return None, None, None

    return expected, computed, passed

def check_rejection(flac_file, category, success, stdout, stderr):
    """Check a decode that failed, or that FAULTY_REJECTIONS says must fail: only the file's own
    error code will do, not a crash or a timeout. Returns (passed, message), or None for a
    decode that rightly succeeded."""
    expected = FAULTY_REJECTIONS.get(Path(flac_file).name[:2]) if category == "faulty" else None
    if success:
        return None if expected is None else (False, "FAIL - Decoded a file it should reject")
    if has_crash_report(stdout, stderr):
        return False, f"FAIL - Crash or sanitizer report: {stderr.strip()[:80]}"
    match = re.search(r"Error code: (-?\d+)", f"{stdout}\n{stderr}")
    if match is None:
        return False, f"FAIL - No error code: {(stderr or stdout).strip()[:80]}"
    if int(match[1]) != expected:
        return False, f"FAIL - Error code {match[1]}, expected {expected or 'a decode'}"
    return True, f"PASS - Rejected with error code {expected}, as expected"


def test_streaming_file(flac_file, chunk_size, category="subset", expect_format_changes=False):
    """Test a single FLAC file using streaming decode with given chunk size. With
    expect_format_changes, the file's format changes mid-stream, so the decode is compared
    segment by segment even if it reports no segments (which then fails)."""
    base_name = Path(flac_file).stem
    streaming_output = RESULTS_DIR / "streaming" / f"{base_name}_chunk{chunk_size}.wav"
    streaming_output.parent.mkdir(parents=True, exist_ok=True)

    remove_segment_files(streaming_output)
    cmd = (f'"{FLAC_TO_WAV}" --streaming {chunk_size} {DECODE_FLAGS} '
           f'"{flac_file}" "{streaming_output}"')
    success, stdout, stderr = run_command(cmd, timeout=120)

    if not success:
        return False, f"Decode failed: {stderr.strip() if stderr else stdout.strip()}"

    normal_output = RESULTS_DIR / category / "our_decoder" / f"{base_name}.wav"
    segments = parse_segment_lines(stdout)
    if segments or expect_format_changes:
        if normal_output.exists():
            return compare_segments_with_reference(segments, normal_output)
        # A streaming-only run has no normal decode to compare with
        return compare_segments_with_ffmpeg(flac_file, segments,
                                            RESULTS_DIR / category / "segments")

    # Check MD5 verification from output
    expected_md5, computed_md5, md5_passed = extract_md5_verification_from_output(stdout)
    if md5_passed is True:
        return True, "PASS - MD5 verified"
    elif md5_passed is False:
        return False, f"FAIL - MD5 mismatch (expected: {expected_md5}, computed: {computed_md5})"
    else:
        # No MD5 in file - compare with normal decode output, or with ffmpeg's in a
        # streaming-only run
        reference, name = normal_output, "normal decode"
        if not reference.exists():
            reference, name = ffmpeg_reference(flac_file, category), "ffmpeg"
        reference_pcm = extract_pcm_from_wav(reference)
        streaming_pcm = extract_pcm_from_wav(streaming_output)
        if reference_pcm is None or streaming_pcm is None:
            return False, f"FAIL - No MD5, and the output or the {name} reference is unreadable"
        if reference_pcm == streaming_pcm:
            return True, f"PASS - Matches {name}"
        return False, (f"FAIL - PCM mismatch with {name} ({len(reference_pcm)} vs "
                       f"{len(streaming_pcm)} bytes)")


def test_single_file(flac_file, category):
    """Test a single FLAC file"""
    result = TestResult(Path(flac_file).name, category)

    # Get bit depth to use appropriate ffmpeg codec
    bit_depth = get_flac_bit_depth(flac_file)

    # Create output paths
    base_name = Path(flac_file).stem
    our_output = RESULTS_DIR / category / "our_decoder" / f"{base_name}.wav"
    ffmpeg_output = RESULTS_DIR / category / "ffmpeg" / f"{base_name}.wav"

    # Ensure output directories exist
    our_output.parent.mkdir(parents=True, exist_ok=True)
    ffmpeg_output.parent.mkdir(parents=True, exist_ok=True)

    # Test our decoder
    remove_segment_files(our_output)
    cmd = f'"{FLAC_TO_WAV}" {DECODE_FLAGS} "{flac_file}" "{our_output}"'
    success, stdout, stderr = run_command(cmd)
    result.our_decode_status = "success" if success else "failed"
    segments = parse_segment_lines(stdout) if success else []
    if not success:
        result.our_decode_error = stderr.strip() if stderr else stdout.strip()
    rejection = check_rejection(flac_file, category, success, stdout, stderr)
    if rejection is not None:
        result.test_passed, result.comparison_result = rejection
        return result
    if segments:
        # The format changed mid-stream: no single reference WAV exists
        work_dir = RESULTS_DIR / category / "segments"
        result.test_passed, result.comparison_result = compare_segments_with_ffmpeg(
            flac_file, segments, work_dir)
        result.pcm_match = result.test_passed
        if result.test_passed:
            md5_error = check_md5_across_changes(flac_file, work_dir)
            if md5_error:
                result.test_passed = False
                result.comparison_result = f"FAIL - {md5_error}"
            else:
                result.comparison_result += " + MD5 verified across the changes"
        flag_error = check_format_change_needs_flag(flac_file, work_dir)
        if flag_error and result.test_passed:
            result.test_passed = False
            result.comparison_result = f"FAIL - {flag_error}"
        return result
    else:
        # Extract MD5 verification from decoder output
        expected_md5, computed_md5, md5_passed = extract_md5_verification_from_output(stdout)
        result.header_md5 = expected_md5
        result.our_md5 = computed_md5
        if md5_passed is not None:
            result.md5_match = md5_passed

    # Test ffmpeg decoder with appropriate codec for bit depth
    codec_arg = get_ffmpeg_codec_for_bit_depth(bit_depth)
    cmd = f'ffmpeg -i "{flac_file}" {codec_arg} -f wav -y "{ffmpeg_output}" 2>&1'
    success, stdout, stderr = run_command(cmd)
    # ffmpeg exits 0 with an empty WAV when it finds no audio: that's no decode
    if success and extract_pcm_from_wav(ffmpeg_output) == b"":
        success = False
        stdout += "\nffmpeg decoded no audio"
    result.ffmpeg_decode_status = "success" if success else "failed"
    if not success:
        result.ffmpeg_decode_error = (stderr + stdout).strip()
        ffmpeg_output.unlink(missing_ok=True)  # Not a reference for ffmpeg_reference()

    # Determine test result based on MD5 verification (primary)
    if result.md5_match is True:
        # MD5 verification passed - this is definitive proof of correct decode
        result.test_passed = True
        result.comparison_result = "PASS - MD5 verified"
    elif result.md5_match is False:
        # MD5 verification failed - decode is incorrect
        result.test_passed = False
        result.comparison_result = "FAIL - MD5 mismatch"
    elif result.md5_match is None:
        # No MD5 in file - fall back to ffmpeg comparison
        if result.ffmpeg_decode_status == "success":
            our_pcm = extract_pcm_from_wav(our_output)
            ffmpeg_pcm = extract_pcm_from_wav(ffmpeg_output)

            if our_pcm is not None and ffmpeg_pcm is not None:
                result.ffmpeg_md5 = compute_md5(ffmpeg_pcm)
                if our_pcm == ffmpeg_pcm:
                    result.pcm_match = True
                    result.test_passed = True
                    result.comparison_result = "PASS - Matches ffmpeg (no MD5 in file)"
                else:
                    result.pcm_match = False
                    result.test_passed = False
                    result.comparison_result = f"FAIL - PCM mismatch with ffmpeg (our: {len(our_pcm)} bytes, ffmpeg: {len(ffmpeg_pcm)} bytes)"
            else:
                result.test_passed = False
                result.comparison_result = "FAIL - Could not extract PCM data"
        else:
            # Our decoder succeeded but no MD5 and ffmpeg failed
            result.test_passed = False
            result.comparison_result = "FAIL - No MD5 available and ffmpeg failed"

    # Secondary check: compare with ffmpeg if both succeeded (for additional validation)
    if result.ffmpeg_decode_status == "success" and result.md5_match is not None:
        our_pcm = extract_pcm_from_wav(our_output)
        ffmpeg_pcm = extract_pcm_from_wav(ffmpeg_output)

        if our_pcm is not None and ffmpeg_pcm is not None:
            result.ffmpeg_md5 = compute_md5(ffmpeg_pcm)
            result.pcm_match = (our_pcm == ffmpeg_pcm)

            # Add note if ffmpeg disagrees with MD5 result
            if result.test_passed and not result.pcm_match:
                result.comparison_result += " (WARNING: ffmpeg output differs)"
            elif not result.test_passed and result.pcm_match:
                result.comparison_result += " (NOTE: ffmpeg output matches despite MD5 fail)"
            elif result.test_passed and result.pcm_match:
                result.comparison_result += " + matches ffmpeg"

    # The PCM comparisons skip the WAV header: its sample rate and channel count (from
    # get_stream_info(), or the first frame of a stream with no STREAMINFO) must match
    # ffmpeg's too. Not the depth: ffmpeg pads odd depths to the next container size.
    if result.test_passed and result.ffmpeg_decode_status == "success":
        ours, theirs = wav_format(our_output), wav_format(ffmpeg_output)
        if ours is None or theirs is None or ours[:2] != theirs[:2]:
            result.test_passed = False
            result.comparison_result = (f"FAIL - WAV rate/channels {ours} differ from "
                                        f"ffmpeg's {theirs}")

    if result.test_passed and is_headerless(flac_file):
        headerless_error = check_headerless_default(flac_file, our_output)
        if headerless_error:
            result.test_passed = False
            result.comparison_result = f"FAIL - {headerless_error}"

    return result

def test_category(category, flac_files=None):
    """Test all files in a category, or the given files from it"""
    results = []

    if flac_files is None:
        flac_files = sorted((TEST_FILES_DIR / category).glob("*.flac"))

    print(f"\nTesting {category} files ({len(flac_files)} files)...")

    tested = run_parallel(lambda f: test_single_file(str(f), category), flac_files)
    for i, (flac_file, result) in enumerate(zip(flac_files, tested), 1):
        print(f"  [{i}/{len(flac_files)}] Testing {flac_file.name}...", end="")
        results.append(result)

        # Print immediate result based on test_passed
        if result.test_passed is True:
            print(" PASS")
        else:
            print(f" {result.comparison_result}")

    return results

def test_streaming(categories, chunk_sizes=None):
    """Test streaming decode with various chunk sizes on the selected categories' files.
    Faulty files have no valid decode to stream, so they are left out."""
    if chunk_sizes is None:
        chunk_sizes = DEFAULT_CHUNK_SIZES

    # A format-change file is compared segment by segment (the decoder holds a frame across
    # calls at each change, which chunked input must not disturb)
    streamed = [category for category in categories if category != "faulty"]
    if not streamed:
        print("\n  Nothing to stream: only faulty files are selected")
        return [], True
    flac_files = []
    all_passed = True
    for category in streamed:
        changes = set()
        if category == "uncommon":
            changes = set(format_change_files())
            all_passed = bool(changes)
        flac_files += [(f, category, f in changes)
                       for f in sorted((TEST_FILES_DIR / category).glob("*.flac"))]
    if not flac_files:
        print(f"\n  FAIL - no files in {', '.join(streamed)}")
        return [], False

    streaming_results = []

    for chunk_size in chunk_sizes:
        print(f"\n  Streaming test with chunk_size={chunk_size} ({len(flac_files)} files)...")
        chunk_passed = 0
        chunk_failed = 0

        tested = run_parallel(lambda entry: test_streaming_file(
            str(entry[0]), chunk_size, entry[1], entry[2]), flac_files,
            path_of=lambda entry: entry[0])
        for i, ((flac_file, _, _), (passed, msg)) in enumerate(zip(flac_files, tested), 1):
            print(f"    [{i}/{len(flac_files)}] {flac_file.name} (chunk={chunk_size})...", end="")

            if passed is True:
                print(" PASS")
                chunk_passed += 1
            else:
                print(f" FAIL - {msg}")
                chunk_failed += 1
                all_passed = False

            streaming_results.append({
                "file": flac_file.name,
                "chunk_size": chunk_size,
                "passed": passed,
                "message": msg
            })

        print(f"  chunk_size={chunk_size}: {chunk_passed} passed, {chunk_failed} failed")

    return streaming_results, all_passed


def extract_max_block_size_from_output(stdout):
    """Extract the max block size from decoder output, or None"""
    for line in stdout.splitlines():
        if "Max block size:" in line:
            try:
                return int(line.split("Max block size:")[1].strip())
            except ValueError:
                return None
    return None


def read_file_bytes(path):
    try:
        return Path(path).read_bytes()
    except OSError:
        return None


CRASH_MARKERS = ("Sanitizer", "runtime error:", CRASH_MARKER)


def has_crash_report(stdout, stderr):
    """True when a run ended in a crash or an ASan or UBSan report"""
    output = f"{stdout}\n{stderr}"
    return any(marker in output for marker in CRASH_MARKERS)


def read_output_files(stdout, output):
    """The bytes of every WAV file one flac_to_wav run wrote: each format segment's when
    the format changed mid-stream, else the one output file"""
    segments = parse_segment_lines(stdout)
    if segments:
        return [read_file_bytes(path) for _, path in segments]
    return [read_file_bytes(output)]


def format_change_files():
    """The uncommon files whose format changes mid-stream (native FLAC). Prints a failure
    when there are none: the uncommon category always has them, so every caller then fails."""
    work_dir = RESULTS_DIR / "uncommon" / "segments"
    files = [f for f in sorted((TEST_FILES_DIR / "uncommon").glob("*.flac"))
             if len(split_at_format_changes(f, work_dir)) > 1]
    if not files:
        print(f"\n  FAIL - no format-change files in {TEST_FILES_DIR / 'uncommon'}")
    return files


def format_change_ogg_files():
    """Ogg FLAC versions of format_change_files(), one frame per packet (ffmpeg stream copy).
    Returns (pairs, passed): passed is False when a conversion failed or there were no
    files, and each failure is printed."""
    ogg_dir = OGG_FLAC_DIR / "uncommon"
    ogg_dir.mkdir(parents=True, exist_ok=True)
    flac_files = format_change_files()
    pairs = []
    passed = bool(flac_files)
    for flac_file in flac_files:
        ogg_file = ogg_dir / (flac_file.stem + ".oga")
        if not ogg_file.exists():
            ok, _, err = run_command(f'ffmpeg -v error -i "{flac_file}" -c:a copy -y "{ogg_file}"')
            if not ok:
                ogg_file.unlink(missing_ok=True)  # Don't reuse a partial file next run
                print(f"\n  FAIL - could not convert {flac_file.name} to Ogg: {err.strip()[:80]}")
                passed = False
                continue
        pairs.append((flac_file, ogg_file))
    return pairs, passed


def partial_output_plan(input_file, out_dir, output_frames_list):
    """Decode a file at full size, for the uint8_t* and int32_t* overloads, as the references
    for its partial output runs, and list those runs: output buffers smaller than a block, for
    each overload, and once combined with small input chunks.
    Returns (references, runs, failure): references maps each overload's flag to its WAV paths,
    runs holds (frames, flag, chunk) tuples, and failure is a (label, passed, message) result
    when a reference decode failed. The callers pass only streams that must decode, so a
    reference that fails, even by a clean rejection, is a failed result too."""
    base_name = Path(input_file).stem
    out_dir.mkdir(parents=True, exist_ok=True)

    references = {}
    max_block_size = None
    for flag in ("", "--output-32bit"):
        ref_output = out_dir / f"{base_name}_ref{'_32' if flag else ''}.wav"
        remove_segment_files(ref_output)
        cmd = f'"{FLAC_TO_WAV}" {flag} {DECODE_FLAGS} "{input_file}" "{ref_output}"'
        success, stdout, stderr = run_command(cmd, timeout=120)
        if not success:
            detail = stderr.strip() if stderr else stdout.strip()
            return None, [], (f"reference{' 32bit' if flag else ''}", False,
                              f"Full-size reference decode failed unexpectedly: {detail[-500:]}")
        segments = parse_segment_lines(stdout)
        references[flag] = [path for _, path in segments] if segments else [ref_output]
        max_block_size = extract_max_block_size_from_output(stdout)

    frame_counts = []
    for spec in output_frames_list:
        if spec == "max-1":
            if max_block_size is None or max_block_size < 2:
                continue
            n = max_block_size - 1
        else:
            n = int(spec)
        if n > 0 and n not in frame_counts:
            frame_counts.append(n)

    runs = []
    for n in frame_counts:
        for flag in ("", "--output-32bit"):
            runs.append((n, flag, None))
    runs.append((PARTIAL_COMBO_OUTPUT_FRAMES, "", PARTIAL_COMBO_CHUNK_SIZE))
    runs.append((PARTIAL_COMBO_OUTPUT_FRAMES, "--output-32bit", PARTIAL_COMBO_CHUNK_SIZE))
    return references, runs, None


def partial_output_run(input_file, out_dir, references, run):
    """Decode a file with one of partial_output_plan()'s runs and check that the output is
    byte-identical to the full-size decode. Returns (label, passed, message)."""
    n, flag, chunk = run
    base_name = Path(input_file).stem
    label = f"frames={n}{' 32bit' if flag else ''}{f' chunk={chunk}' if chunk else ''}"
    out = out_dir / f"{base_name}_f{n}{'_32' if flag else ''}{f'_c{chunk}' if chunk else ''}.wav"
    streaming = f"--streaming {chunk}" if chunk else ""
    cmd = (f'"{FLAC_TO_WAV}" {streaming} --output-frames {n} {flag} '
           f'{DECODE_FLAGS} "{input_file}" "{out}"')
    success, stdout, stderr = run_command(cmd, timeout=300)
    if not success:
        return (label, False, f"Decode failed: {stderr.strip() if stderr else stdout.strip()}")
    data = read_output_files(stdout, out)
    expected = [read_file_bytes(path) for path in references[flag]]
    for _, seg_path in parse_segment_lines(stdout):
        seg_path.unlink(missing_ok=True)
    out.unlink(missing_ok=True)
    if None not in data and data == expected:
        return (label, True, "PASS")
    ref_len = [len(d) if d is not None else None for d in expected]
    out_len = [len(d) if d is not None else None for d in data]
    return (label, False,
            f"FAIL - output differs from full-size decode ({out_len} vs {ref_len} bytes)")


def test_partial_output(input_files, out_dir, title, output_frames_list=None):
    """Run the partial output tests on a list of files; returns True if all passed. Every
    file's references decode first, then each run is its own task, so one large file's runs
    spread across the workers."""
    if output_frames_list is None:
        output_frames_list = DEFAULT_OUTPUT_FRAMES

    print(f"\n  {title} partial output ({len(input_files)} files, frames={','.join(output_frames_list)})...")
    plans = list(run_parallel(
        lambda f: partial_output_plan(f, out_dir, output_frames_list), input_files))
    tasks = [(input_file, references, run)
             for input_file, (references, runs, _) in zip(input_files, plans) for run in runs]
    run_results = run_parallel(lambda task: partial_output_run(task[0], out_dir, *task[1:]),
                               tasks, path_of=lambda task: task[0])

    passed_count = 0
    failed_count = 0
    for i, (input_file, (_, runs, failure)) in enumerate(zip(input_files, plans), 1):
        print(f"    [{i}/{len(input_files)}] {Path(input_file).name}...", end="")
        results = [failure] if failure else [next(run_results) for _ in runs]
        failures = [(label, msg) for label, passed, msg in results if not passed]
        passed_count += sum(1 for _, passed, _ in results if passed)
        failed_count += len(failures)
        if failures:
            print(" FAIL")
            for label, msg in failures:
                print(f"      {label}: {msg}")
        else:
            print(f" PASS ({len(results)} runs)")

    print(f"  {title} partial output: {passed_count} runs passed, {failed_count} failed")
    if passed_count == 0 and failed_count == 0:
        # No files: nothing was compared, so never report a pass
        print(f"  {title} partial output: FAIL - no comparisons ran")
        return False
    return failed_count == 0


def convert_flac_to_ogg(flac_file, ogg_output):
    """Convert a FLAC file to Ogg FLAC, preserving MD5 signature.
    Tries flac CLI first (re-encodes, preserves MD5), falls back to
    ffmpeg stream copy for files flac CLI can't handle."""
    cmd = f'flac --ogg -f -o "{ogg_output}" "{flac_file}" 2>&1'
    success, stdout, stderr = run_command(cmd, timeout=30)
    if success:
        return True
    cmd = f'ffmpeg -i "{flac_file}" -c:a copy -y "{ogg_output}" 2>&1'
    success, stdout, stderr = run_command(cmd, timeout=30)
    return success


def generate_ogg_flac_files(category="subset"):
    """Generate Ogg FLAC versions of test files for a given category"""
    category_dir = TEST_FILES_DIR / category
    ogg_dir = OGG_FLAC_DIR / category
    ogg_dir.mkdir(parents=True, exist_ok=True)

    flac_files = sorted(category_dir.glob("*.flac"))
    ogg_files = []
    failed = []

    def convert(flac_file):
        ogg_file = ogg_dir / (flac_file.stem + ".oga")
        return ogg_file.exists() or convert_flac_to_ogg(str(flac_file), str(ogg_file))

    for flac_file, converted in zip(flac_files, run_parallel(convert, flac_files)):
        if converted:
            ogg_files.append((str(flac_file), str(ogg_dir / (flac_file.stem + ".oga"))))
        else:
            failed.append(flac_file.name)

    return ogg_files, failed


def test_ogg_flac_file(ogg_file, native_wav_file):
    """Test a single Ogg FLAC file by decoding and comparing with native FLAC output"""
    base_name = Path(ogg_file).stem
    ogg_output = RESULTS_DIR / "ogg_flac" / f"{base_name}.wav"
    ogg_output.parent.mkdir(parents=True, exist_ok=True)

    cmd = f'"{FLAC_TO_WAV}" "{ogg_file}" "{ogg_output}"'
    success, stdout, stderr = run_command(cmd, timeout=60)

    if not success:
        return False, f"Decode failed: {stderr.strip() if stderr else stdout.strip()}"

    # Check MD5 verification from output
    expected_md5, computed_md5, md5_passed = extract_md5_verification_from_output(stdout)
    if md5_passed is True:
        # Also compare PCM with native FLAC output for extra validation
        if Path(native_wav_file).exists():
            ogg_pcm = extract_pcm_from_wav(ogg_output)
            native_pcm = extract_pcm_from_wav(native_wav_file)
            if ogg_pcm is not None and native_pcm is not None and ogg_pcm != native_pcm:
                return False, "FAIL - MD5 passed but PCM differs from native FLAC"
        return True, "PASS - MD5 verified"
    elif md5_passed is False:
        return False, f"FAIL - MD5 mismatch (expected: {expected_md5}, computed: {computed_md5})"
    else:
        # No MD5 - compare with ffmpeg's decode of the Ogg file itself
        # (Can't compare with native FLAC since ffmpeg may change bit depth during Ogg muxing,
        # e.g. 8-bit FLAC gets upconverted to 16-bit in Ogg FLAC)
        ffmpeg_ogg_output = RESULTS_DIR / "ogg_flac" / f"{base_name}_ffmpeg.wav"
        bit_depth = get_flac_bit_depth(ogg_file)
        codec_arg = get_ffmpeg_codec_for_bit_depth(bit_depth)
        cmd = f'ffmpeg -i "{ogg_file}" {codec_arg} -f wav -y "{ffmpeg_ogg_output}" 2>&1'
        ff_success, _, _ = run_command(cmd)
        if ff_success:
            ogg_pcm = extract_pcm_from_wav(ogg_output)
            ffmpeg_pcm = extract_pcm_from_wav(ffmpeg_ogg_output)
            if ogg_pcm is not None and ffmpeg_pcm is not None:
                if ogg_pcm == ffmpeg_pcm:
                    return True, "PASS - Matches ffmpeg decode of Ogg (no MD5 in file)"
                else:
                    return False, f"FAIL - PCM mismatch with ffmpeg Ogg decode ({len(ogg_pcm)} vs {len(ffmpeg_pcm)} bytes)"
        return None, "UNKNOWN - No MD5 and ffmpeg Ogg decode failed"


def test_ogg_flac_streaming(ogg_file, chunk_size):
    """Test a single Ogg FLAC file with streaming decode"""
    base_name = Path(ogg_file).stem
    streaming_output = RESULTS_DIR / "ogg_streaming" / f"{base_name}_chunk{chunk_size}.wav"
    streaming_output.parent.mkdir(parents=True, exist_ok=True)

    cmd = f'"{FLAC_TO_WAV}" --streaming {chunk_size} "{ogg_file}" "{streaming_output}"'
    success, stdout, stderr = run_command(cmd, timeout=120)

    if not success:
        return False, f"Decode failed: {stderr.strip() if stderr else stdout.strip()}"

    # Check MD5 verification from output
    expected_md5, computed_md5, md5_passed = extract_md5_verification_from_output(stdout)
    if md5_passed is True:
        return True, "PASS - MD5 verified"
    elif md5_passed is False:
        return False, f"FAIL - MD5 mismatch (expected: {expected_md5}, computed: {computed_md5})"
    else:
        # No MD5 - compare with normal ogg decode output
        normal_output = RESULTS_DIR / "ogg_flac" / f"{base_name}.wav"
        if normal_output.exists():
            normal_pcm = extract_pcm_from_wav(normal_output)
            streaming_pcm = extract_pcm_from_wav(streaming_output)
            if normal_pcm is not None and streaming_pcm is not None:
                if normal_pcm == streaming_pcm:
                    return True, "PASS - Matches normal Ogg decode"
                else:
                    return False, f"FAIL - PCM mismatch ({len(normal_pcm)} vs {len(streaming_pcm)} bytes)"
        return None, "UNKNOWN - No MD5 and no normal decode reference"


def wav_format(wav_file):
    """(sample rate, channels, valid bits per sample) from a WAV file's fmt chunk, the bits
    from WAVE_FORMAT_EXTENSIBLE's valid-bits field when present; None if unreadable"""
    try:
        data = Path(wav_file).read_bytes()
    except OSError:
        return None
    pos = 12
    while pos + 8 <= len(data):
        chunk_id, size = data[pos:pos + 4], int.from_bytes(data[pos + 4:pos + 8], 'little')
        if chunk_id == b'fmt ':
            fmt = data[pos + 8:pos + 8 + size]
            if size < 16:
                return None
            rate = int.from_bytes(fmt[4:8], 'little')
            channels = int.from_bytes(fmt[2:4], 'little')
            if int.from_bytes(fmt[0:2], 'little') == 0xFFFE and size >= 20:
                return rate, channels, int.from_bytes(fmt[18:20], 'little')
            return rate, channels, int.from_bytes(fmt[14:16], 'little')
        pos += 8 + size + size % 2
    return None


def wav_valid_bits(wav_file):
    """Valid bits per sample from a WAV file's fmt chunk, or None"""
    fmt = wav_format(wav_file)
    return fmt[2] if fmt else None


def compare_32bit_with_native(native_wav, wav_32):
    """Check that a 32-bit output WAV holds the native WAV's samples left-justified.
    Returns (passed, message), passed None when a file can't be read."""
    fmt_native, fmt_32 = wav_format(native_wav), wav_format(wav_32)
    pcm_32 = extract_pcm_from_wav(wav_32)
    pcm_native = extract_pcm_from_wav(native_wav)
    if fmt_native is None or fmt_32 is None or pcm_32 is None or pcm_native is None:
        return None, "UNKNOWN - Could not extract PCM data"
    if fmt_native[:2] != fmt_32[:2]:
        return False, (f"FAIL - 32-bit WAV is {fmt_32[0]} Hz, {fmt_32[1]} channels; native is "
                       f"{fmt_native[0]} Hz, {fmt_native[1]} channels")
    bit_depth = fmt_native[2]

    native_bytes = (bit_depth + 7) // 8
    num_samples = len(pcm_native) // native_bytes

    if len(pcm_32) != num_samples * 4:
        return False, f"FAIL - Sample count mismatch: 32-bit has {len(pcm_32)//4} samples, native has {num_samples}"

    # Compare: left-shift native samples to 32-bit and verify they match
    shift = 32 - bit_depth
    mismatch_count = 0
    first_mismatch = None

    for i in range(num_samples):
        # Read native sample
        if native_bytes == 1:
            # 1-byte WAV is unsigned (0-255) at any bit depth, convert to signed for comparison
            native_val = pcm_native[i] - 128
        else:
            native_val = int.from_bytes(
                pcm_native[i * native_bytes:(i + 1) * native_bytes], 'little',
                signed=True)

        # For non-byte-aligned, the native output is LSB-padded in the container
        # The decoder pads non-byte-aligned samples by left-shifting within their container
        # So a 12-bit sample in a 16-bit container has the sample in the upper 12 bits
        # We need to account for this padding
        container_bits = native_bytes * 8
        if bit_depth != container_bits:
            # Native output is already left-shifted within its container by (container_bits - bit_depth)
            # To get true 32-bit left-justified, shift by (32 - container_bits)
            expected_32 = native_val << (32 - container_bits)
        else:
            expected_32 = native_val << shift

        # Handle sign extension to int32
        if expected_32 >= (1 << 31):
            expected_32 -= (1 << 32)
        if expected_32 < -(1 << 31):
            expected_32 += (1 << 32)

        # Read 32-bit sample
        actual_32 = int.from_bytes(pcm_32[i * 4:(i + 1) * 4], 'little', signed=True)

        if actual_32 != expected_32:
            mismatch_count += 1
            if first_mismatch is None:
                first_mismatch = (i, expected_32, actual_32)

    if mismatch_count > 0:
        idx, expected, actual = first_mismatch
        return False, f"FAIL - {mismatch_count} sample mismatches (first at [{idx}]: expected {expected}, got {actual})"

    return True, "PASS - Cross-check passed"


def test_32bit_file(flac_file, category):
    """Test a single FLAC file using --output-32bit and verify correctness"""
    base_name = Path(flac_file).stem
    output_32bit = RESULTS_DIR / "32bit" / f"{base_name}_32bit.wav"
    output_32bit.parent.mkdir(parents=True, exist_ok=True)

    remove_segment_files(output_32bit)
    cmd = f'"{FLAC_TO_WAV}" --output-32bit {DECODE_FLAGS} "{flac_file}" "{output_32bit}"'
    success, stdout, stderr = run_command(cmd, timeout=120)

    rejection = check_rejection(flac_file, category, success, stdout, stderr)
    if rejection is not None:
        return rejection

    # Check MD5 verification from output
    expected_md5, computed_md5, md5_passed = extract_md5_verification_from_output(stdout)
    if md5_passed is False:
        return False, f"FAIL - MD5 mismatch (expected: {expected_md5}, computed: {computed_md5})"

    # Cross-compare: decode normally, then verify 32-bit output matches native left-shifted
    normal_output = RESULTS_DIR / "32bit" / f"{base_name}_normal.wav"
    remove_segment_files(normal_output)
    cmd_normal = f'"{FLAC_TO_WAV}" {DECODE_FLAGS} "{flac_file}" "{normal_output}"'
    norm_success, norm_stdout, _ = run_command(cmd_normal, timeout=120)

    if not norm_success:
        if md5_passed is True:
            return True, "PASS - MD5 verified (normal decode unavailable for cross-check)"
        return None, "UNKNOWN - Normal decode failed and no MD5"

    # One (native, 32-bit) WAV pair per format segment; the bit depth comes from the native
    # WAV itself, since STREAMINFO's can be wrong (faulty file 03) or change mid-stream
    native_segments = parse_segment_lines(norm_stdout)
    segments_32 = parse_segment_lines(stdout)
    if len(native_segments) != len(segments_32):
        return False, (f"FAIL - 32-bit decode has {len(segments_32)} segments, native has "
                       f"{len(native_segments)}")
    for i, ((fmt_native, _), (fmt_32, _)) in enumerate(zip(native_segments, segments_32)):
        if fmt_native != fmt_32:
            return False, f"FAIL - segment {i} is {fmt_32} in 32-bit mode, {fmt_native} native"
    if native_segments:
        pairs = [(native, seg32) for (_, native), (_, seg32) in zip(native_segments, segments_32)]
    else:
        pairs = [(normal_output, output_32bit)]

    for native_wav, wav_32 in pairs:
        ok, msg = compare_32bit_with_native(native_wav, wav_32)
        if ok is not True:
            if ok is None and md5_passed is True:
                return True, "PASS - MD5 verified (could not read WAV for cross-check)"
            return ok, msg

    if md5_passed is True:
        return True, "PASS - MD5 verified + cross-check passed"
    elif md5_passed is None:
        return True, "PASS - Cross-check passed (no MD5 in file)"
    else:
        return True, "PASS - Cross-check passed"


def test_32bit_output(category="subset", flac_files=None):
    """Test 32-bit output mode for all files in a category, or the given files"""
    if flac_files is None:
        flac_files = sorted((TEST_FILES_DIR / category).glob("*.flac"))

    print(f"\n  32-bit output test ({len(flac_files)} files)...")
    passed_count = 0
    failed_count = 0

    tested = run_parallel(lambda f: test_32bit_file(str(f), category), flac_files)
    for i, (flac_file, (passed, msg)) in enumerate(zip(flac_files, tested), 1):
        print(f"    [{i}/{len(flac_files)}] {flac_file.name}...", end="")

        if passed is True:
            print(" PASS")
            passed_count += 1
        else:
            print(f" FAIL - {msg}")
            failed_count += 1

    print(f"  32-bit output: {passed_count} passed, {failed_count} failed")
    return failed_count == 0


def test_ogg_format_changes(chunk_sizes):
    """Decode the uncommon format-change files wrapped in Ogg (a packet per frame, by ffmpeg
    stream copy) whole and in each chunk size, and compare every segment with the native
    decode's. A format change must not lose the rest of an Ogg packet."""
    work_dir = RESULTS_DIR / "uncommon" / "segments"
    pairs, all_passed = format_change_ogg_files()
    print(f"\n  Ogg FLAC format-change files ({len(pairs)} files)...")
    out_dir = RESULTS_DIR / "ogg_flac"
    out_dir.mkdir(parents=True, exist_ok=True)
    for flac_file, ogg_file in pairs:
        reference = RESULTS_DIR / "uncommon" / "our_decoder" / f"{flac_file.stem}.wav"
        for chunk_size in [None] + list(chunk_sizes):
            streaming = f"--streaming {chunk_size} " if chunk_size else ""
            label = f"chunk={chunk_size}" if chunk_size else "whole"
            output = out_dir / f"{flac_file.stem}_{label}.wav"
            remove_segment_files(output)
            print(f"    {ogg_file.name} ({label})...", end="")
            ok, stdout, stderr = run_command(
                f'"{FLAC_TO_WAV}" {streaming}--split-on-format-change "{ogg_file}" "{output}"',
                timeout=120)
            segments = parse_segment_lines(stdout) if ok else []
            if not ok:
                passed, msg = False, f"Decode failed: {stderr.strip()[:80]}"
            elif reference.exists():
                passed, msg = compare_segments_with_reference(segments, reference)
            else:
                # An Ogg-only run has no native decode to compare with
                passed, msg = compare_segments_with_ffmpeg(str(flac_file), segments, work_dir)
            if passed is True:
                print(" PASS")
            else:
                print(f" FAIL - {msg}")
                all_passed = False
    return all_passed


def test_ogg_flac(category="subset", run_normal=True, run_streaming=True, chunk_sizes=None):
    """Run Ogg FLAC tests: normal decode and/or streaming with various chunk sizes"""
    if chunk_sizes is None:
        chunk_sizes = DEFAULT_CHUNK_SIZES

    # Generate Ogg FLAC files
    print("\nGenerating Ogg FLAC test files...")
    ogg_files, gen_failed = generate_ogg_flac_files(category)
    print(f"  Generated {len(ogg_files)} files, {len(gen_failed)} failed")
    for name in gen_failed:
        print(f"    FAIL - could not convert {name}")

    if not ogg_files:
        print("  FAIL - no Ogg FLAC files to test")
        return False

    all_passed = not gen_failed

    if run_normal:
        # Normal decode test
        print(f"\n  Normal Ogg FLAC decode ({len(ogg_files)} files)...")
        normal_passed = 0
        normal_failed = 0

        tested = run_parallel(lambda pair: test_ogg_flac_file(
            pair[1], RESULTS_DIR / category / "our_decoder" / (Path(pair[0]).stem + ".wav")),
            ogg_files, path_of=lambda pair: pair[0])
        for i, ((_, ogg_file), (passed, msg)) in enumerate(zip(ogg_files, tested), 1):
            base_name = Path(ogg_file).name
            print(f"    [{i}/{len(ogg_files)}] {base_name}...", end="")

            if passed is True:
                print(" PASS")
                normal_passed += 1
            else:
                print(f" FAIL - {msg}")
                normal_failed += 1
                all_passed = False

        print(f"  Normal Ogg decode: {normal_passed} passed, {normal_failed} failed")

    if not run_streaming:
        return all_passed

    # Streaming tests
    for chunk_size in chunk_sizes:
        print(f"\n  Ogg FLAC streaming chunk_size={chunk_size} ({len(ogg_files)} files)...")
        chunk_passed = 0
        chunk_failed = 0

        tested = run_parallel(lambda pair: test_ogg_flac_streaming(pair[1], chunk_size),
                              ogg_files, path_of=lambda pair: pair[0])
        for i, ((_, ogg_file), (passed, msg)) in enumerate(zip(ogg_files, tested), 1):
            base_name = Path(ogg_file).name
            print(f"    [{i}/{len(ogg_files)}] {base_name} (chunk={chunk_size})...", end="")

            if passed is True:
                print(" PASS")
                chunk_passed += 1
            else:
                print(f" FAIL - {msg}")
                chunk_failed += 1
                all_passed = False

        print(f"  chunk_size={chunk_size}: {chunk_passed} passed, {chunk_failed} failed")

    return all_passed


def generate_report(all_results):
    """Generate test report"""
    timestamp = datetime.now().strftime("%Y-%m-%d %H:%M:%S")

    # Calculate statistics
    stats = {
        "total": len(all_results),
        "passed": sum(1 for r in all_results if r.test_passed is True),
        "failed": sum(1 for r in all_results if r.test_passed is not True),
    }

    # Generate text report
    report_lines = [
        "=" * 80,
        "FLAC Decoder Test Report",
        f"Generated: {timestamp}",
        "=" * 80,
        "",
        "SUMMARY",
        "-" * 40,
        f"Total files tested: {stats['total']}",
        f"Passed (bit-perfect): {stats['passed']} ({stats['passed']*100//stats['total'] if stats['total'] else 0}%)",
        f"Failed: {stats['failed']}",
        "",
    ]

    # Detailed results by category
    for category in TEST_CATEGORIES:
        category_results = [r for r in all_results if r.category == category]
        if not category_results:
            continue

        report_lines.extend([
            "",
            f"{category.upper()} FILES ({len(category_results)} files)",
            "-" * 40,
        ])

        for result in category_results:
            status = "PASS" if result.test_passed is True else "FAIL"
            report_lines.append(f"{status} {result.filename}: {result.comparison_result}")

            # Show MD5 details if there was a mismatch
            if result.md5_match is False and result.header_md5:
                report_lines.append(f"    Expected MD5: {result.header_md5}")
                report_lines.append(f"    Computed MD5: {result.our_md5}")

            # Show ffmpeg comparison details if relevant
            if result.pcm_match is not None:
                ffmpeg_status = "matches" if result.pcm_match else "differs"
                report_lines.append(f"    ffmpeg comparison: {ffmpeg_status}")

            if result.our_decode_error:
                report_lines.append(f"    Our decoder error: {result.our_decode_error}")
            if result.ffmpeg_decode_error and "ffmpeg failed" in result.comparison_result:
                report_lines.append(f"    ffmpeg error: {result.ffmpeg_decode_error[:100]}")

    # Ensure results directory exists
    RESULTS_DIR.mkdir(parents=True, exist_ok=True)

    # Write text report
    report_text = "\n".join(report_lines)
    report_file = RESULTS_DIR / "test_report.txt"
    with open(report_file, "w") as f:
        f.write(report_text)

    # Also save JSON report for programmatic access
    json_report = {
        "timestamp": timestamp,
        "summary": stats,
        "results": [
            {
                "file": r.filename,
                "category": r.category,
                "our_status": r.our_decode_status,
                "ffmpeg_status": r.ffmpeg_decode_status,
                "test_passed": r.test_passed,
                "pcm_match": r.pcm_match,
                "md5_match": r.md5_match,
                "result": r.comparison_result,
                "header_md5": r.header_md5,
                "our_md5": r.our_md5,
                "ffmpeg_md5": r.ffmpeg_md5,
            }
            for r in all_results
        ]
    }

    json_file = RESULTS_DIR / "test_report.json"
    with open(json_file, "w") as f:
        json.dump(json_report, f, indent=2)

    return report_text, report_file, json_file

def main():
    """Main test runner"""
    global FLAC_TO_WAV, JOBS
    parser = argparse.ArgumentParser(description="FLAC Decoder Test Suite")
    parser.add_argument(
        "--format",
        choices=["all", "flac", "ogg"],
        default="all",
        help="Which formats to test: flac (native only), ogg (Ogg FLAC only), all (default)",
    )
    parser.add_argument(
        "--mode",
        choices=["all", "normal", "streaming", "32bit", "partial"],
        default="normal",
        help="Which test modes to run: normal (full-frame decode, default), streaming (chunked), "
        "32bit (32-bit output), partial (output buffers smaller than a block), all",
    )
    parser.add_argument(
        "--output-frames",
        type=str,
        default=None,
        help="Comma-separated output buffer sizes in interleaved frames for partial output "
        "tests; 'max-1' is one less than the stream's max block size (default: 1,7,100,max-1)",
    )
    parser.add_argument(
        "--chunk-sizes",
        type=str,
        default=None,
        help="Comma-separated chunk sizes for streaming tests (default: 1,37,256,1024)",
    )
    parser.add_argument(
        "--build-dir",
        type=str,
        default=None,
        help="Path to build directory containing flac_to_wav binary",
    )
    parser.add_argument(
        "--categories",
        type=str,
        default=None,
        help="Comma-separated test categories (default: subset,uncommon,faulty)",
    )
    parser.add_argument(
        "--jobs",
        type=int,
        default=JOBS,
        help=f"Files to test at once (default: CPU count, {JOBS})",
    )
    args = parser.parse_args()

    JOBS = max(1, args.jobs)
    if args.build_dir:
        FLAC_TO_WAV = Path(args.build_dir).resolve() / "flac_to_wav"
    else:
        FLAC_TO_WAV = DEFAULT_FLAC_TO_WAV

    if args.categories is not None:
        categories = [s.strip() for s in args.categories.split(",")]
        unknown = [c for c in categories if c not in TEST_CATEGORIES]
        if unknown:
            parser.error(f"unknown categories: {', '.join(map(repr, unknown))}")
    else:
        categories = TEST_CATEGORIES

    run_flac = args.format in ("all", "flac")
    run_ogg = args.format in ("all", "ogg")
    run_normal = args.mode in ("all", "normal")
    run_streaming = args.mode in ("all", "streaming")
    run_32bit = args.mode in ("all", "32bit")
    run_partial = args.mode in ("all", "partial")
    # Faulty files have no streaming, partial output or Ogg tests, and Ogg has no 32-bit ones
    any_valid = set(categories) != {"faulty"}
    if not ((run_flac and (run_normal or run_32bit or any_valid))
            or (run_ogg and args.mode != "32bit" and any_valid)):
        parser.error("these options select no tests")
    if args.output_frames:
        output_frames_list = [s.strip() for s in args.output_frames.split(",")]
    else:
        output_frames_list = DEFAULT_OUTPUT_FRAMES

    if args.chunk_sizes:
        chunk_sizes = [int(s.strip()) for s in args.chunk_sizes.split(",")]
    else:
        chunk_sizes = DEFAULT_CHUNK_SIZES

    print("FLAC Decoder Test Suite")
    print("=" * 40)

    # Check prerequisites
    if not FLAC_TO_WAV.exists():
        print(f"Error: flac_to_wav not found at {FLAC_TO_WAV}")
        print("Please build it first:")
        print("  cmake -B build")
        print("  cmake --build build")
        return 1

    if not TEST_FILES_DIR.exists():
        print(f"Error: Test files not found at {TEST_FILES_DIR}")
        print("Please clone the test files:")
        print("  git clone --depth 1 https://github.com/ietf-wg-cellar/flac-test-files.git test/flac-test-files")
        return 1

    for category in categories:
        if not any((TEST_FILES_DIR / category).glob("*.flac")):
            print(f"Error: no FLAC files in {TEST_FILES_DIR / category}")
            return 1

    # Check ffmpeg
    success, _, _ = run_command("ffmpeg -version")
    if not success:
        print("Error: ffmpeg not found. Please install ffmpeg.")
        return 1

    print(f"Found flac_to_wav at {FLAC_TO_WAV}")
    print(f"Found test files at {TEST_FILES_DIR}")
    print(f"ffmpeg is available")
    print(f"Format filter: {args.format}")
    print(f"Mode filter: {args.mode}")
    if run_streaming:
        print(f"Chunk sizes: {chunk_sizes}")
    print()

    any_failed = False

    if run_flac:
        if run_normal:
            # Run tests for each category
            all_results = []
            for category in categories:
                results = test_category(category)
                all_results.extend(results)

            # Generate report
            print("\nGenerating report...")
            report_text, report_file, json_file = generate_report(all_results)

            # Print summary
            print("\n" + "=" * 40)
            print("TEST COMPLETE")
            print("=" * 40)

            stats = {
                "total": len(all_results),
                "passed": sum(1 for r in all_results if r.test_passed is True),
                "failed": sum(1 for r in all_results if r.test_passed is not True),
            }

            print(f"Total: {stats['total']} files")
            print(f"Passed: {stats['passed']} ({stats['passed']*100//stats['total'] if stats['total'] else 0}%)")
            print(f"Failed: {stats['failed']}")
            print()
            print(f"Full report saved to: {report_file}")
            print(f"JSON report saved to: {json_file}")

            if stats['failed'] > 0:
                any_failed = True

        if run_streaming:
            # Run streaming tests
            print("\n" + "=" * 40)
            print("STREAMING TESTS")
            print("=" * 40)
            streaming_results, streaming_all_passed = test_streaming(categories, chunk_sizes)

            if not streaming_all_passed:
                any_failed = True
                print("\nStreaming tests: SOME FAILURES")
            else:
                print("\nStreaming tests: ALL PASSED")

    if run_flac and run_32bit:
        print("\n" + "=" * 40)
        print("32-BIT OUTPUT TESTS")
        print("=" * 40)
        # This section's own result: any_failed also carries earlier sections' failures
        bit32_passed = True
        for category in categories:
            if not test_32bit_output(category):
                bit32_passed = False
        if not bit32_passed:
            any_failed = True
            print("\n32-bit output tests: SOME FAILURES")
        else:
            print("\n32-bit output tests: ALL PASSED")

    if run_flac and run_partial:
        print("\n" + "=" * 40)
        print("PARTIAL OUTPUT TESTS")
        print("=" * 40)
        partial_passed = True
        for category in categories:
            if category == "faulty":
                continue  # Only valid streams have a full-size decode to match
            flac_files = [str(f) for f in sorted((TEST_FILES_DIR / category).glob("*.flac"))]
            if not test_partial_output(flac_files, RESULTS_DIR / "partial" / category,
                                       f"Native FLAC {category}", output_frames_list):
                partial_passed = False
        if not partial_passed:
            any_failed = True
            print("\nPartial output tests: SOME FAILURES")
        else:
            print("\nPartial output tests: ALL PASSED")

    if run_ogg and (run_normal or run_streaming) and ("subset" in categories
                                                       or "uncommon" in categories):
        # Ogg versions of the subset files, and of the uncommon files whose format changes
        # (respects the mode filter)
        print("\n" + "=" * 40)
        print("OGG FLAC TESTS")
        print("=" * 40)
        ogg_all_passed = True
        if "subset" in categories:
            ogg_all_passed = test_ogg_flac(run_normal=run_normal, run_streaming=run_streaming,
                                           chunk_sizes=chunk_sizes)
        if "uncommon" in categories and not test_ogg_format_changes(
                chunk_sizes if run_streaming else []):
            ogg_all_passed = False

        if not ogg_all_passed:
            any_failed = True
            print("\nOgg FLAC tests: SOME FAILURES")
        else:
            print("\nOgg FLAC tests: ALL PASSED")

    if run_ogg and run_partial and ("subset" in categories or "uncommon" in categories):
        ogg_inputs = []
        converted = True
        if "subset" in categories:
            ogg_files, gen_failed = generate_ogg_flac_files("subset")
            converted = not gen_failed
            for name in gen_failed:
                print(f"    FAIL - could not convert {name}")
            ogg_inputs += [ogg for _, ogg in ogg_files]
        if "uncommon" in categories:
            change_pairs, change_passed = format_change_ogg_files()
            converted = converted and change_passed
            ogg_inputs += [str(ogg) for _, ogg in change_pairs]
        if not test_partial_output(ogg_inputs, RESULTS_DIR / "partial" / "ogg",
                                   "Ogg FLAC", output_frames_list) or not converted:
            any_failed = True
            print("\nOgg FLAC partial output tests: SOME FAILURES")
        else:
            print("\nOgg FLAC partial output tests: ALL PASSED")

    # Return non-zero if any tests failed
    return 0 if not any_failed else 1

if __name__ == "__main__":
    sys.exit(main())
