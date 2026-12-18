# Vulkan Video Test Framework

A comprehensive testing framework for Vulkan Video codec implementations, supporting both encoding and decoding operations across H.264, H.265, AV1, and VP9 codecs.

## Quick Start

```bash
# Build the project first (from repository root)
cmake -B BUILD -DCMAKE_BUILD_TYPE=Release
cmake --build BUILD --parallel

# Run all tests (auto-downloads test samples)
python3 tests/vvs_test_runner.py

# Run only H.264 decoder tests
python3 tests/vvs_test_runner.py --decoder-only --codec h264

# Run only encoder tests with verbose output
python3 tests/vvs_test_runner.py --encoder-only --verbose

# List all available test samples
python3 tests/vvs_test_runner.py --list-samples

# Run a specific test by name
python3 tests/vvs_test_runner.py --test "h264_4k_main"
```

## Table of Contents

- [Quick Start](#quick-start)
- [Framework Components](#framework-components)
- [Usage Examples](#usage-examples)
- [Command Line Options](#command-line-options)
- [Configuration Reference](#configuration-reference)
  - [Decode Samples Format](#decode-samples-format)
  - [Encode Samples Format](#encode-samples-format)
  - [Goldens](#goldens)
  - [Negative Cells](#negative-cells)
  - [Test Skip List](#test-skip-list)
- [Advanced Topics](#advanced-topics)
  - [Fluster Test Suite Compatibility](#fluster-test-suite-compatibility)
  - [MD5 Verification](#md5-verification)
  - [Asset Management](#asset-management)
- [Unit Tests](#unit-tests)

---

## Framework Components

### Core Scripts

- **`vvs_test_runner.py`** - Unified test entry point that runs encoder, decoder, or both tests
- **`libs/video_test_framework_encode.py`** - Encoder test framework classes (library module)
- **`libs/video_test_framework_decode.py`** - Decoder test framework classes (library module)


### Configuration Files

- **`encode_samples.json`** - Encoder test definitions with YUV input files
- **`decode_samples.json`** - Decoder test definitions with codec samples
- **`skipped_samples.json`** - Test skipped list with conditions for skipping tests
- **`validation_allowlist.json`** - Errors of the validation layer an encode may report and still pass (see [Validation Layer](#validation-layer))

### Unit Tests

The `unit_tests/` directory contains pytest-based tests that validate the framework itself without running actual video encoding/decoding.

#### Running Unit Tests

```bash
# Run all unit tests
pytest tests/unit_tests/ -v

# Run specific test file
pytest tests/unit_tests/test_cli.py -v

# Run tests matching a pattern
pytest tests/unit_tests/ -v -k "skip"
```

#### Test Coverage

| File | Description |
|------|-------------|
| `test_cli.py` | CLI argument parsing and option handling |
| `test_skip_list.py` | Skip list pattern matching and filtering |
| `test_filter_suite.py` | Test suite filtering by codec, pattern, and skip rules |
| `test_sample_configs.py` | Sample configuration classes (DecodeTestSample, EncodeTestSample) |
| `test_status_determination.py` | Return code to test status mapping |
| `test_utils.py` | Utility functions (file hashing, checksum verification) |



### Decode Samples Format

The `decode_samples.json` file defines decoder test cases:

```json
{
  "samples": [
    {
      "name": "h264_4k_main",
      "codec": "h264",
      "description": "Test H.264 decoding with 4K main profile sample",
      "expected_output_md5": "716a1a1999bd67ed129b07c749351859",
      "source_url": "https://storage.googleapis.com/vulkan-video-samples/avc/4k_26_ibp_main.h264",
      "source_checksum": "1b6c2fa6ea7cb8fac8064036d8729f668e913ea7cf3860009924789b8edf042f",
      "source_filepath": "video/avc/4k_26_ibp_main.h264"
    }
  ]
}
```

#### Decode Sample Fields

| Field | Required | Description |
|-------|----------|-------------|
| `name` | Yes | Unique test identifier (used with `--test` option) |
| `codec` | Yes | Codec type: `h264`, `h265`, `av1`, `vp9` |
| `description` | No | Human-readable test description |
| `expected_output_md5` | No | MD5 of the RAW decoded surface. Layout-dependent — see [Goldens](#goldens) |
| `expected_output_y4m_md5` | No | MD5 of Y4M output. Portable across GPUs — prefer this |
| `write_output` | No | `true` asks the decoder for its Y4M output even without a golden, so that the output path (the frame writers) runs; nothing checks the output |
| `expected_result` | No | `success` (default) or `unsupported` — see [Negative Cells](#negative-cells) |
| `expected_vk_result` | No | For a negative cell, the exact `VkResult` the rejection must carry |
| `source_url` | Yes | URL to download the test sample |
| `source_checksum` | Yes | SHA256 checksum of the source file |
| `source_filepath` | Yes | Relative path where the file is stored in `resources/` |

#### Adding New Decode Samples

To add a new decode test sample to `decode_samples.json`:

1. **Prepare the video file** - Ensure you have the codec sample file (e.g., `.h264`, `.h265`, `.ivf`, `.obu`)

2. **Calculate the SHA256 checksum** of the source file:
   ```bash
   sha256sum your_video_file.h264
   ```

3. **Generate the expected MD5 output** using the `generate_sample_md5.py` script:
   ```bash
   # For a local file
   python3 tests/generate_sample_md5.py path/to/your_video_file.h264

   # For multiple files
   python3 tests/generate_sample_md5.py video1.h264 video2.h265 video3.ivf
   ```

   The script will:
   - Use ffmpeg to decode the video and calculate the MD5 hash of the raw YUV output
   - Display the result in a format ready to copy into your JSON configuration
   - Handle multiple files in a single run

   Example output:
   ```
   Calculating MD5 for: clip-a.h264
   ✓ MD5: 9a629a99a9870197022265fcb1fc4bb2

   ======================================================================
   RESULTS
   ======================================================================
   clip-a.h264:
     "expected_output_md5": "9a629a99a9870197022265fcb1fc4bb2"
   ```

4. **Upload the file** to a publicly accessible URL (e.g., cloud storage)

5. **Add the entry** to `decode_samples.json`:
   ```json
   {
     "name": "your_test_name",
     "codec": "h264",
     "description": "Brief description of the test case",
     "expected_output_md5": "MD5_from_generate_sample_md5.py",
     "source_url": "https://storage.example.com/path/to/file.h264",
     "source_checksum": "SHA256_from_sha256sum",
     "source_filepath": "video/avc/your_file.h264"
   }
   ```

6. **Test the new entry**:
   ```bash
   # Run only your new test
   python3 tests/vvs_test_runner.py --decoder-only --test "your_test_name"

   # Verify MD5 validation works
   python3 tests/vvs_test_runner.py --decoder-only --test "your_test_name" --verbose
   ```

**Notes:**
- The `expected_output_md5` field is optional but highly recommended for validation
- The framework will automatically download the file from `source_url` to `resources/{source_filepath}`
- Use descriptive names that indicate codec, resolution, or specific features being tested
- The `source_checksum` ensures file integrity after download

### Encode Samples Format

The `encode_samples.json` file defines encoder test cases:

```json
{
  "samples": [
    {
      "name": "h264_main_profile",
      "codec": "h264",
      "profile": "main",
      "extra_args": null,
      "description": "Test H.264 Main profile encoding",
      "width": 352,
      "height": 288,
      "source_url": "https://storage.googleapis.com/vulkan-video-samples/yuv/352x288_15_i420.yuv",
      "source_checksum": "6e0e1a026717237f9546dfbd29d5e2ebbad0a993cdab38921bb43291a464ccd4",
      "source_filepath": "video/yuv/352x288_15_i420.yuv"
    }
  ]
}
```

#### Encode Sample Fields

| Field | Required | Description |
|-------|----------|-------------|
| `name` | Yes | Unique test identifier (used with `--test` option) |
| `codec` | Yes | Codec type: `h264`, `h265`, `av1` |
| `profile` | No | Encoding profile (e.g., `baseline`, `main`, `high`, `high444`, `main10`) |
| `extra_args` | No | Array of extra command-line arguments for the encoder |
| `description` | No | Human-readable test description |
| `validate_with_decoder` | No | `true` (default). Set `false` when the profile is encodable but not decodable on the same hardware |
| `expected_result` | No | `success` (default) or `unsupported` — see [Negative Cells](#negative-cells) |
| `expected_vk_result` | No | For a negative cell, the exact `VkResult` the rejection must carry |
| `width` | Yes | Input video width in pixels |
| `height` | Yes | Input video height in pixels |
| `source_url` | Yes | URL to download the YUV input file |
| `source_checksum` | Yes | SHA256 checksum of the source file |
| `source_filepath` | Yes | Relative path where the file is stored in `resources/` |
| `rate_control_check` | No | Measure the encoded stream against its rate-control target — see [Rate Control Checks](#rate-control-checks) |
| `quality_check` | No | Thresholds of the PSNR check, which runs on every sample that encodes, or `false` to turn it off — see [PSNR Check](#psnr-check) |
| `validation_layer` | No | `true` runs the encode under the Khronos validation layer when the layer is installed, `false` never does; without it `--validation-layer` decides — see [Validation Layer](#validation-layer) |

#### Rate Control Checks

A sample with a `rate_control_check` object is measured after it encodes and decodes: ffprobe lists
the size of every frame (no decoding) and counts the decoded frames, and
`libs/video_test_rate_control.py` compares them with the target. The result line prints the
measurements, and the JSON results carry them under `rate_control`.

| Key | Required | Meaning |
|-----|----------|---------|
| `target_bitrate` | Yes | The `--averageBitrate` of the sample, in bits per second |
| `frame_rate` | No | Frames per second; defaults to the encoder's 30000/1001 |
| `vbv_buffer_size` | No | The `--vbvBufferSize`, in bits; enables the VBV overflow count |
| `expected_frames` | No | Limit: the stream and the decoded output must both have this many frames |
| `max_bitrate_error` | No | Limit: largest allowed average-bitrate error, as a fraction (0.35 = ±35%) |
| `max_frame_ratio` | No | Limit: largest allowed frame size, as a multiple of the per-frame budget |
| `max_vbv_overflows` | No | Limit: largest allowed number of frames that overflow the VBV model |

Limits that are absent are measured and reported but not enforced. A stream that cannot be
measured (no ffprobe on `PATH`, an unreadable stream) fails the check. Unknown keys are rejected
when the samples load, so a misspelled limit cannot disable itself.

The `*_ll_cbr_svbv`, `*_ull_cbr_svbv` and `*_ull_cbr_svbv_downsampled` cells, one set per codec,
target the ultra-low-latency (ULL) tuning, which some implementations run with downsampled pictures where the
application supplies them: the same 90-frame stream at CBR 300 kbps with a single-frame VBV,
encoded with the low-latency tuning (the control), with the ULL tuning, and with the ULL tuning
and application-produced 2x2 downsampled pictures (`--downsampledPictures 1`,
`VK_NV_video_encode_downsampled_pictures`). Compare their rate-control lines; the downsampled
cells report NOT_SUPPORTED where the extension is not available.

#### PSNR Check

Every sample that encodes, and passes the checks before it, is decoded again with ffmpeg in
software, independently of the GPU's decoder, and `libs/video_test_quality.py` measures the PSNR
of each decoded picture against the source picture it codes, plane by plane:

- the stream must decode to as many pictures as were encoded: the source's, `--numFrames` when
  given, from `--startFrame`, repeating the source with `--repeatInputFrames`;
- decoded picture i codes source picture `--startFrame` + i, modulo the source's length when the
  input repeats;
- samples are compared at the source's depth (`--inputBpp`) and chroma format
  (`--inputChromaSubsampling`), with no conversion;
- with `--encodeWidth`/`--encodeHeight` below the source's extent the encoder codes the top-left
  window of that size of each source picture, and the pictures are compared with that window;
- a decoded picture larger than the window, as AV1 codes 1080 rows as 1088, is cropped to the
  window, and may exceed it by less than 16 samples each way.

| Key | Meaning |
|-----|---------|
| `min_mean_psnr` | Lowest mean PSNR of each plane over the pictures, in dB; 30 when not given |
| `min_picture_psnr` | Lowest PSNR of each plane of the worst picture, in dB; not checked when not given |
| `exact_extent` | The picture's extent must equal the window: a larger coded extent must be cropped in the stream (H.264 frame cropping, H.265 conformance window, AV1 render size, which the check reads from the frame header) |
| `per_driver` | Thresholds for one driver, by the name the framework detects (`nvidia`, `radv`, `anv`, ...): an object with `min_mean_psnr` and/or `min_picture_psnr`, which replace the sample's own on that driver |

The thresholds in `encode_samples.json` are calibrated on known-good builds on NVIDIA RTX 3080 Ti,
RTX 4080 and RTX 5080 GPUs, over repeated runs: `min_mean_psnr` is the lowest mean of any plane
minus 0.5 dB, and `min_picture_psnr` the lowest worst picture of any plane minus 2 dB, both rounded
down to 0.1 dB. The margins cover the run-to-run variation of rate-controlled encodes. Recalibrate a
sample when its command line or source changes.

Another driver's encoder makes other rate control and mode decisions, so its quality differs from
NVENC's at the same settings. A sample whose stream is valid and close to the source on such a
driver, but below the NVIDIA thresholds, gets a `per_driver` entry calibrated the same way on that
driver: measured mean minus 0.5 dB, measured worst picture minus 2 dB, rounded down to 0.1 dB, for
the thresholds the driver misses only. For example:

```json
"quality_check": {
  "min_mean_psnr": 44.5,
  "min_picture_psnr": 40.8,
  "per_driver": {"radv": {"min_mean_psnr": 44.1, "min_picture_psnr": 37.8}}
}
```

The `radv` entries are calibrated on a Radeon 610M (VCN 3) with Mesa 26.2.4.

The result line prints the means and the worst picture, and the JSON results carry them under
`quality`. The check needs ffmpeg and ffprobe on `PATH`, and is faster with numpy. A sample can turn
it off with `"quality_check": false`, and a run with `--no-quality-check`.

#### Validation Layer

With `--validation-layer` every encode runs under the Khronos validation layer
(`VK_LAYER_KHRONOS_validation`), and a sample with `"validation_layer": true` runs under it in
every run where the layer is installed. These are the samples whose defects only the layer sees,
such as a session sized below the device's minimum extent. `libs/video_test_validation_layer.py`
runs the check:

- the layer is the one the Vulkan loader loads: the first manifest of it in `VK_ADD_LAYER_PATH`,
  then in `VK_LAYER_PATH` or the loader's default directories; a layer found only in
  `VULKAN_SDK` is added to `VK_ADD_LAYER_PATH` for the encode. On Windows the loader's registry
  is not read, so set one of those variables;
- the layer writes its messages to `validation_layer_<sample>.log` in the results directory,
  which it creates when the encoder creates its Vulkan instance, and drops no repeated message;
- an error of the layer fails a sample that encoded, unless `validation_allowlist.json` lists it.
  A layer that wrote no log never loaded, and fails the sample too. Warnings are reported and do
  not fail it;
- `--validation-layer` refuses to run when the layer is not installed; a sample that asks for the
  layer runs without it, and its result line says it was not checked.

The result line prints the errors, the allowed errors and the warnings by VUID, and the JSON
results carry them under `validation_layer`. The log is removed with the stream when the sample
passes, unless `--keep-files` is given.

Each entry of `validation_allowlist.json`, under `encode`, names an error the layer reports for a
valid encode:

| Key | Required | Meaning |
|-----|----------|---------|
| `vuid` | Yes | The error's VUID, or a pattern of it with `*` and `?` |
| `reason` | Yes | Why the encode is valid usage, or why the layer reports it |
| `codecs` | No | The codecs whose encodes it applies to; all when not given |
| `drivers` | No | The drivers it applies to, by the name the framework detects (`radv`, `anv`, `nvidia`, ...); all when not given, none when the driver is not known |
| `min_layer_version` | No | The oldest layer that reports it, as the `api_version` of the layer's manifest |
| `max_layer_version` | No | The newest layer that reports it; give it when a later layer is fixed |
| `message` | No | Text the message must contain, to name one structure or one case of a VUID |
| `bug_url` | No | Where the report or its fix is tracked |

Unknown keys are rejected when the allowlist loads.

#### Extra Arguments Example

```json
{
  "name": "h264_cbr_ratecontrol",
  "codec": "h264",
  "profile": "high",
  "extra_args": [
    "--rateControlMode", "cbr",
    "--averageBitrate", "2000000"
  ],
  "description": "Test H.264 CBR rate control",
  "width": 352,
  "height": 288,
  "source_url": "...",
  "source_checksum": "...",
  "source_filepath": "video/yuv/352x288_15_i420.yuv"
}
```

#### Adding New Encode Samples

To add a new encode test sample to `encode_samples.json`:

1. **Prepare the input file** - The encoder supports two input formats:

   **Raw YUV (I420 format):**
   ```bash
   # Convert video to raw YUV I420 format
   ffmpeg -i input_video.mp4 -pix_fmt yuv420p -f rawvideo output_352x288.yuv

   # For 10-bit content (P010 format)
   ffmpeg -i input_video.mp4 -pix_fmt p010le -f rawvideo output_1920x1080_10bit.yuv
   ```

   **Y4M (YUV4MPEG2) format** (recommended - includes dimension metadata):
   ```bash
   ffmpeg -i input_video.mp4 -pix_fmt yuv420p output.y4m
   ```

2. **Note the video dimensions** - For raw YUV files, you must track the width and height separately (YUV files don't contain dimension metadata). Include dimensions in the filename for clarity (e.g., `352x288_15_i420.yuv`). For Y4M files, the encoder automatically parses dimensions from the file header.

3. **Calculate the SHA256 checksum** of the source file:
   ```bash
   sha256sum your_input_file.yuv
   # or
   sha256sum your_input_file.y4m
   ```

4. **Upload the file** to a publicly accessible URL (e.g., cloud storage)

5. **Add the entry** to `encode_samples.json`:
   ```json
   {
     "name": "your_test_name",
     "codec": "h264",
     "profile": "main",
     "extra_args": null,
     "description": "Brief description of the test case",
     "width": 352,
     "height": 288,
     "source_url": "https://storage.example.com/path/to/file.yuv",
     "source_checksum": "SHA256_from_sha256sum",
     "source_filepath": "video/yuv/your_file.yuv"
   }
   ```

   **Note:** For Y4M files, `width` and `height` are still required in the JSON for framework validation, but the encoder will use dimensions from the Y4M header.

6. **Test the new entry**:
   ```bash
   # Run only your new test
   python3 tests/vvs_test_runner.py --encoder-only --test "your_test_name"

   # With verbose output to see encoder command
   python3 tests/vvs_test_runner.py --encoder-only --test "your_test_name" --verbose
   ```

**Notes:**
- The framework will automatically download the file from `source_url` to `resources/{source_filepath}`
- Use descriptive names that indicate codec, profile, resolution, or specific features being tested
- The `source_checksum` ensures file integrity after download
- The `extra_args` field allows passing additional encoder arguments for specific test scenarios (e.g., rate control modes, GOP settings)
- Unlike decode tests, encode tests don't use MD5 verification since encoder output varies based on implementation
- Supported codecs for encoding are: `h264`, `h265`, `av1` (VP9 encoding is not supported)
- Common profiles: `baseline`, `main`, `high` (H.264), `main`, `main10` (H.265/AV1)
- **Validation:** By default, the encoder test framework runs a decode pass on the encoded output to verify the bitstream is valid and decodable. This can be disabled with `--no-validate-with-decoder`

### Goldens

`expected_output_md5` hashes the **raw decoded surface**. Its byte layout follows
the decode output image, so a GPU that returns a different plane arrangement
produces a different hash for pixel-identical output. A raw golden is therefore
only meaningful on the architecture that minted it: the HEVC Main 12 4:2:0 raw
golden is an RTX 5080 hash, and an RTX 3080 Ti does not reproduce it even though
it decodes that clip sample-exactly against an independent ffmpeg reference.

Two mechanisms, in order of preference:

**1. `expected_output_y4m_md5` — the portable golden.** The decoder is run with
`--y4m`, and Y4M is always planar and carries its geometry and sample layout in
the header, so identical pixels hash identically on any architecture. Use this
for anything above 8-bit, where surface layouts vary most. When present it takes
precedence over the raw golden.

**2. Per-GPU maps — for values that legitimately differ.** Either golden may be
an object keyed by a GPU-name fragment instead of a string:

```json
"expected_output_md5": {
  "RTX 50": "ac24b7aa36f93823d52fa4c996f7b74b",
  "RTX 30": "5af6903636807c4c2ed4c431cfc8023f",
  "default": "..."
}
```

Matching is case-insensitive against the detected GPU name, and the longest
matching fragment wins, so `RTX 3080 Ti` overrides a broader `RTX 30`. A GPU that
matches nothing and has no `default` gets **no check** rather than someone else's
hash — silence is better than failing correct pixels against a foreign layout.

**Minting.** Confirm the output against an independent decoder *in the same run
that records the hash*. Re-recording whatever the decoder emitted turns a golden
into a tautology: it will agree with a regression as readily as with a fix. The
12-bit cells were each verified pixel-exact against ffmpeg at mint time.

### Negative Cells

Some profiles are ones the hardware genuinely cannot do. On NVIDIA: VP9 Profile 3
(4:2:2 at any bit depth), H.264 4:4:4 **decode**, 12-bit **encode**, AV1 High and
Professional **encode**. The correct behaviour is a clean capability rejection, and a
negative cell is how a suite says so — without one the choice is to leave the cell red
forever or to skip it, and both make a correct rejection indistinguishable from an
untested one.

A negative cell inverts the pass condition:

```json
{
  "name": "vp9_profile3_12_422_4k_unsupported",
  "codec": "vp9",
  "expected_result": "unsupported",
  "expected_vk_result": "VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR",
  "source_url": "",
  "source_checksum": "3f1af89f...",
  "source_filepath": "video/vp9-12/vp9_profile3_12_422_4k.ivf"
}
```

It passes only when the app exits `EX_UNAVAILABLE` (69) **and** the named `VkResult`
appears in the output. Three things fail it, each for a different reason:

| Outcome | Verdict | Why it matters |
|---------|---------|----------------|
| Rejected with the named `VkResult` | **PASS** | The hardware limit is real and reported properly |
| Ran successfully | **FAIL** | The driver started accepting a profile it cannot do. No positive cell can catch this — there is no positive cell for an unsupported profile |
| Rejected, different `VkResult` | **FAIL** | Something else failed: a missing file, an unrelated capability. Without the check, either would score as "correctly unsupported" |
| Crashed / errored | **FAIL** | An abort is not a clean rejection |

`expected_vk_result` is optional; omit it and exit 69 alone suffices. Valid names are
listed in `VK_RESULT_CODES` in `libs/video_test_config_base.py`, and an unrecognised
name is an error rather than a check that silently does nothing.

**Portability.** These cells assert *NVIDIA hardware* behaviour. On an implementation
that genuinely supports one of these profiles the cell will fail — which is the correct
signal to look. Resolve it with a skip-list entry scoped to that driver, not by deleting
the cell.

**Generating the inputs.** `scripts/gen_negative_test_content.sh` builds the H.264 4:4:4
stream and the 12-bit raw input from the public YUVs the suite already downloads, and
gates each artifact afterwards (a 4:4:4 stream that is quietly 4:2:0 would make the
rejection an accident). The VP9 Profile 3 clip comes from the memory-compression repo's
`scripts/gen_12bit_decode_clips.sh`, alongside the positive 12-bit clips, so all the
12-bit artifacts share one master and differ only by format.

### Test Skip List

The framework uses a skip list system to skip tests that are known to fail on specific platforms or GPU drivers. By default, tests listed in `skipped_samples.json` are skipped.

#### Skip List Format

```json
{
  "version": "1.0",
  "description": "Test skip list for Vulkan Video Samples test framework",
  "skipped_tests": [
    {
      "name": "av1_basic_10bit",
      "type": "decode",
      "format": "vvs",
      "drivers": ["all"],
      "platforms": ["all"],
      "reproduction": "always",
      "reason": "10-bit AV1 decoding not yet supported",
      "bug_url": "",
      "date_added": "2025-01-27"
    }
  ]
}
```

#### Skip List Fields

| Field | Required | Values | Description |
|-------|----------|--------|-------------|
| `name` | Yes | test name or pattern | Supports wildcards (e.g., `av1_*_10bit`) |
| `type` | Yes | `decode`, `encode` | Test type (decoder or encoder test) |
| `format` | Yes | `vvs`, `fluster`, `soothe` | Test suite format |
| `drivers` | Yes | array | GPU drivers to skip: `all`, `nvidia`, `nvk`, `intel`, `anv`, `amd`, `radv` |
| `platforms` | Yes | array | OS platforms: `all`, `windows`, `linux` (defined but not enforced) |
| `reproduction` | Yes | `always`, `flaky` | Whether failure is consistent |
| `reason` | No | free text | Human-readable explanation |
| `bug_url` | No | URL | Link to tracking issue |
| `date_added` | No | YYYY-MM-DD | When the skip entry was added |

#### Driver Values

- `nvidia` - NVIDIA proprietary driver
- `nvk` - NVK (open-source NVIDIA via Mesa)
- `intel` - Intel proprietary/legacy driver
- `anv` - ANV (Intel Vulkan via Mesa)
- `amd` - AMD proprietary (AMDGPU-PRO)
- `radv` - RADV (AMD Vulkan via Mesa)
- `all` - Matches any driver

#### Skip List Examples

```bash
# Run tests ignoring the skip list (run all tests)
python3 vvs_test_runner.py --ignore-skip-list

# Run only skipped tests (useful for testing fixes)
python3 vvs_test_runner.py --only-skipped

# Use a custom skip list
python3 vvs_test_runner.py --skip-list my_skip_list.json
```


### Usage Examples

#### Run All Tests
```bash
python3 vvs_test_runner.py
```

#### Run Encoder Tests Only
```bash
python3 vvs_test_runner.py --encoder-only --codec h264
```

#### Run Specific Test Pattern
```bash
python3 vvs_test_runner.py --test "*baseline*" --verbose
```

#### Export Results to JSON
```bash
python3 vvs_test_runner.py --export-json results.json
```

### Command Line Options

#### Common Options (all frameworks)

- `--encoder PATH` / `-e` - Path to vk-video-enc-test executable
- `--decoder PATH` / `-d` - Path to vk-video-dec-test executable
- `--work-dir PATH` / `-w` - Working directory for test files
- `--codec {h264,h265,av1,vp9}` / `-c` - Filter by specific codec (encoder only supports h264,h265,av1)
- `--test PATTERN` / `-t` - Filter by test name pattern (supports wildcards)
- `--list-samples` - List all available test samples and exit
- `--verbose` / `-v` - Show detailed command execution
- `--keep-files` - Keep output artifacts (decoded/encoded files) for debugging
- `--no-auto-download` - Skip automatic download of missing/corrupt sample files
- `--export-json FILE` / `-j` - Export results to JSON file
- `--deviceID ID` - Vulkan device ID to use for testing (decimal or hex with 0x prefix)
- `--timeout SECONDS` - Per-test timeout in seconds (default: 120)
- `--skip-list FILE` - Path to custom skip list JSON file (default: skipped_samples.json)
- `--ignore-skip-list` - Ignore the skip list and run all tests
- `--only-skipped` - Run only skipped tests
- `--show-skipped` - Show skipped tests in summary output
- `--decode-test-suite FILE` - Path to custom decode test suite JSON file
- `--encode-test-suite FILE` - Path to custom encode test suite JSON file

#### Framework Selection

- `--encoder-only` - Run only encoder tests
- `--decoder-only` - Run only decoder tests

#### Decode-Specific Options

- `--decode-display` - Enable display output for decode tests (removes --noPresent flag)
- `--no-verify-md5` - Disable MD5 verification of decoded output

#### Encode-Specific Options

- `--no-validate-with-decoder` - Disable validation of encoder output with decoder
- `--no-quality-check` - Do not measure the PSNR of the encoded stream against its source (see [PSNR Check](#psnr-check))
- `--validation-layer` - Run each encode under the Khronos validation layer and fail a sample on any error of the layer that `validation_allowlist.json` does not list (see [Validation Layer](#validation-layer))
- `--decoder-args ARGS` - Additional arguments to pass to decoder during validation

---

## Configuration Reference

### Test Status Types

- **SUCCESS** - Test passed successfully
- **NOT_SUPPORTED** - Feature not supported by hardware/driver (exit code 69, EX_UNAVAILABLE)
- **CRASH** - Application crashed (exit code ±6, SIGABRT)
- **ERROR** - Other failure conditions

### The Run's Verdict

The runner exits 0 when no test failed or crashed and at least one passed. A run in which
nothing passed, every cell not supported or skipped, verified nothing and exits 1, unless
`--allow-no-pass` is given: the CI job passes it on its runner, which has no Vulkan Video
device.

### Test Naming Convention

Tests are automatically prefixed with their type for display:
- **Decoder tests** - Prefixed with `decode_` (e.g., `decode_h264_4k_main`)
- **Encoder tests** - Prefixed with `encode_` (e.g., `encode_h264_main_profile`)

When filtering tests with `--test`, you can use either the base name or the prefixed name:
```bash
# These are equivalent - run a specific test by base name or full name
python3 vvs_test_runner.py --test "h264_4k_main"
python3 vvs_test_runner.py --test "decode_h264_4k_main"

# Run only decoder tests (using prefix)
python3 vvs_test_runner.py --test "decode_*"

# Run only H.264 encoder tests
python3 vvs_test_runner.py --test "encode_h264_*"

# Run all AV1 tests (both encode and decode)
python3 vvs_test_runner.py --test "av1_*"
```

---

## Advanced Topics

### Asset Management

The framework automatically downloads required test assets. Assets are cached in the `resources/` directory and verified by SHA256 checksums. Use `--no-auto-download` to disable this behavior.

### Fluster Test Suite Compatibility

The framework supports [Fluster](https://github.com/fluendo/fluster) test suite format for decoder tests. When a Fluster JSON file is provided via `--decode-test-suite`, the framework will:

- Automatically detect the Fluster format (presence of `test_vectors` field)
- Download and extract zip archives containing test vectors
- Convert test vectors to internal format with proper MD5 verification
- Extract files to `resources/fluster/{codec}/{suite_name}/`
- Cache extracted files to avoid re-downloading

Example usage:
```bash
# Use Fluster JVT-AVC_V1 test suite
python3 vvs_test_runner.py --decoder-only --decode-test-suite path/to/JVT-AVC_V1.json

# Filter specific tests from Fluster suite
python3 vvs_test_runner.py --decoder-only --decode-test-suite JVT-AVC_V1.json --test "*baseline*"
```

**Note**: Fluster format is only supported for decode tests, not encode tests.

### MD5 Verification

For decoder tests, the framework can verify the correctness of decoded output by comparing MD5 hashes:

- When `expected_output_md5` is specified in `decode_samples.json`, the decoder will validate that output raw YUV data has the md5 value.
- If hashes don't match, the test is marked as **ERROR** (failed)
- Use `--no-verify-md5` to disable MD5 verification
- MD5 values can be generated using: `ffmpeg -i input.h264 -f md5 -`

### Results Format

JSON export includes:
- Test summary with counts by status type
- Individual test results with timing and status information
- Support for both encoder and decoder test results in unified format

### Running Specific Test Types

Use `--encoder-only` or `--decoder-only` to run a single test type:

```bash
# List available samples
python3 vvs_test_runner.py --list-samples

# Encoder tests only
python3 vvs_test_runner.py --encoder-only

# Decoder tests only with display
python3 vvs_test_runner.py --decoder-only --decode-display
```
