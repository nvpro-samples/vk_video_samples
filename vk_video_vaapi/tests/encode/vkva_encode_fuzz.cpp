/*
 * Copyright 2026 NVIDIA Corporation.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *    http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * The encode translators' fuzz targets. fuzz_vaapi_encode_h264, fuzz_vaapi_encode_h265 and
 * fuzz_vaapi_encode_av1 give a codec's translator an encode context the fuzzer chooses
 * (VkVaEncodeFuzz.h): a configuration and its pictures' buffers. Every packet the translator accepts
 * goes through VkVaPacketCheck; a value out of its range aborts, as a crash does, so an invalid
 * input must become a VA error, never an out-of-range Std value. They are built with libFuzzer
 * (BUILD_FUZZERS, clang).
 *
 * Without libFuzzer the same source builds vkva-encode-fuzz-replay, which CTest runs with any
 * compiler and any sanitizer:
 *
 *   vkva-encode-fuzz-replay --codec h264|h265|av1 [--mutations N] [--save-failures <dir>]
 *                           [--seeds] [<input or directory>...] [--regressions] [<input or directory>...]
 *       runs each input, and N copies of it with a few bytes changed: copy m of an input is the same
 *       on every run, drawn from the input's bytes and m; exit status 1 when an accepted packet fails
 *       the range check, or when no input ran. The inputs after --seeds are a client's own encodes:
 *       the translator must accept every picture of each, unchanged. The inputs after --regressions (and
 *       those before either) may be refused. --save-failures writes each failing input to the directory
 *       as <input>-m<m>.fuzz
 *   vkva-encode-fuzz-replay --codec c --write-seeds <dir> [--max-pictures N] <capture>...
 *       writes each encode context of the codec in the captures as a seed, <capture>-ctx<id>.fuzz,
 *       with its first N pictures when N is given
 */

#if VA_API_SUPPORT

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "VkVaEncodeCapture.h"
#include "VkVaEncodeFuzz.h"
#include "VkVaEncodeTranslator.h"
#include "VkVaPacketCheck.h"
#include "VkVaTrace.h"

using namespace vk::video::vaapi;
namespace enc = vk::video::enc;

namespace {

struct RunCounts {
    uint64_t inputs = 0;
    uint64_t pictures = 0;
    uint64_t accepted = 0;
    uint64_t failures = 0;
};

// How an input's pictures must fare: a fuzzer's input may be refused; a seed, a client's own encode, may not.
enum class Expect { AnyStatus, Accepted };

VkVaCaptureCodec CodecOf(const std::string& name) {
    return (name == "h264")   ? VkVaCaptureCodec::H264
           : (name == "h265") ? VkVaCaptureCodec::H265
           : (name == "av1")  ? VkVaCaptureCodec::AV1
                              : VkVaCaptureCodec::Unset;
}

// One input through its codec's translator, each accepted packet through the range check. *why holds
// the first range failure, or, when every picture must be accepted, the first refusal.
bool RunOne(VkVaCaptureCodec codec, const uint8_t* data, size_t size, Expect expect, RunCounts* counts, std::string* why) {
    VkVaFuzzInput input;
    if (!VkVaFuzzDecode(data, size, codec, &input)) {
        return true;
    }
    std::unique_ptr<VkVaEncodeTranslator> translator = VkVaEncodeTranslator::Create(input.config);
    if (!translator) {
        return true;
    }
    counts->inputs++;
    VkVaPacketCheck check(input.config);
    size_t index = 0;
    for (const VkVaFuzzRecord& record : input.records) {
        if (record.destroy) {
            translator->Forget(record.surface);
            continue;
        }
        const VkVaEncodeInput in = VkVaFuzzEncodeInputOf(record);
        enc::EncodePacket packet;
        std::string reason;
        counts->pictures++;
        if (translator->Translate(in, &packet, &reason) == VA_STATUS_SUCCESS) {
            counts->accepted++;
            std::string failure;
            if (!check.Check(packet, &failure)) {
                *why = "picture " + std::to_string(index) + ": an accepted packet with " + failure;
                return false;
            }
        } else if (expect == Expect::Accepted) {
            *why = "picture " + std::to_string(index) + " of a client's encode refused: " + reason;
            return false;
        }
        index++;
    }
    return true;
}

}  // namespace

#ifdef VKVA_FUZZ_CODEC

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const VkVaCaptureCodec codec = CodecOf(VKVA_FUZZ_CODEC);
    RunCounts counts;
    std::string why;
    if (!RunOne(codec, data, size, Expect::AnyStatus, &counts, &why)) {
        fprintf(stderr, "fuzz_vaapi_encode_%s: %s\n", VKVA_FUZZ_CODEC, why.c_str());
        abort();
    }
    return 0;
}

#else

namespace {

bool ReadFile(const std::string& path, std::vector<uint8_t>* bytes) {
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) {
        return false;
    }
    bytes->clear();
    uint8_t chunk[65536];
    size_t n = 0;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        bytes->insert(bytes->end(), chunk, chunk + n);
    }
    fclose(f);
    return true;
}

// The files of a directory, sorted, or the path itself.
std::vector<std::string> InputsOf(const std::string& path) {
    struct stat st = {};
    if ((stat(path.c_str(), &st) != 0) || !S_ISDIR(st.st_mode)) {
        return {path};
    }
    std::vector<std::string> files;
    if (DIR* dir = opendir(path.c_str())) {
        while (const dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if ((name != ".") && (name != "..")) {
                files.push_back(path + "/" + name);
            }
        }
        closedir(dir);
    }
    std::sort(files.begin(), files.end());
    return files;
}

// xorshift32: the mutations of an input, the same on every run.
uint32_t NextRandom(uint32_t& state) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

// A copy of input with one to four bytes after the header changed: set to a random value, to 0, to
// 0xff or flipped in one bit.
std::vector<uint8_t> Mutate(const std::vector<uint8_t>& input, uint32_t seed) {
    std::vector<uint8_t> out = input;
    if (out.size() <= 8) {
        return out;
    }
    uint32_t state = seed | 1u;
    const uint32_t changes = 1 + (NextRandom(state) % 4);
    for (uint32_t i = 0; i < changes; i++) {
        const size_t at = 8 + (NextRandom(state) % (out.size() - 8));
        switch (NextRandom(state) % 4) {
            case 0:
                out[at] = static_cast<uint8_t>(NextRandom(state));
                break;
            case 1:
                out[at] = 0;
                break;
            case 2:
                out[at] = 0xff;
                break;
            default:
                out[at] ^= static_cast<uint8_t>(1u << (NextRandom(state) % 8));
                break;
        }
    }
    return out;
}

int WriteSeeds(VkVaCaptureCodec codec, const std::string& dir, uint32_t maxPictures, const std::vector<std::string>& captures) {
    int written = 0;
    for (const std::string& capture : captures) {
        VkVaTraceReader reader;
        std::string error;
        if (!reader.Open(capture, &error)) {
            fprintf(stderr, "vkva-encode-fuzz-replay: %s: %s\n", capture.c_str(), error.c_str());
            return 1;
        }
        std::map<uint32_t, VkVaTraceRecord> configs;
        std::map<uint32_t, VkVaFuzzInput> contexts;
        std::map<uint32_t, uint32_t> pictures;
        std::vector<uint32_t> order;
        VkVaTraceRecord r;
        while (reader.Next(&r, &error)) {
            switch (r.kind) {
                case VkVaTraceKind::Config:
                    configs[r.id] = r;
                    break;
                case VkVaTraceKind::Context: {
                    VkVaCaptureEncoder encoder;
                    if (VkVaCaptureEncoderOf(r, configs, &encoder) && (encoder.codec == codec)) {
                        contexts[r.id].config = encoder.config;
                        order.push_back(r.id);
                    }
                    break;
                }
                case VkVaTraceKind::DestroySurfaces:
                    for (auto& [id, input] : contexts) {
                        for (uint32_t surface : r.ids) {
                            VkVaFuzzRecord record;
                            record.destroy = true;
                            record.surface = surface;
                            input.records.push_back(record);
                        }
                    }
                    break;
                case VkVaTraceKind::Picture: {
                    const auto found = contexts.find(r.id);
                    if ((found != contexts.end()) && (pictures[r.id]++ < maxPictures)) {
                        VkVaFuzzRecord record;
                        record.surface = r.target;
                        record.buffers = r.buffers;
                        found->second.records.push_back(std::move(record));
                    }
                    break;
                }
                default:
                    break;
            }
        }
        if (!error.empty()) {
            fprintf(stderr, "vkva-encode-fuzz-replay: %s: %s\n", capture.c_str(), error.c_str());
            return 1;
        }
        std::string base = capture.substr(capture.find_last_of('/') + 1);
        for (uint32_t id : order) {
            const std::vector<uint8_t> bytes = VkVaFuzzEncode(contexts[id], codec);
            char name[32];
            snprintf(name, sizeof(name), "-ctx%08x.fuzz", id);
            const std::string path = dir + "/" + base + name;
            FILE* f = fopen(path.c_str(), "wb");
            if ((f == nullptr) || (fwrite(bytes.data(), 1, bytes.size(), f) != bytes.size())) {
                fprintf(stderr, "vkva-encode-fuzz-replay: cannot write %s\n", path.c_str());
                if (f != nullptr) {
                    fclose(f);
                }
                return 1;
            }
            fclose(f);
            written++;
        }
    }
    printf("vkva-encode-fuzz-replay: %d seeds written to %s\n", written, dir.c_str());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    VkVaCaptureCodec codec = VkVaCaptureCodec::Unset;
    std::string codecName;
    std::string seedDir;
    std::string failureDir;
    uint32_t mutations = 0;
    uint32_t maxPictures = UINT32_MAX;
    std::vector<std::pair<std::string, Expect> > paths;
    Expect expect = Expect::AnyStatus;
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        if ((arg == "--codec") && (i + 1 < argc)) {
            codecName = argv[++i];
            codec = CodecOf(codecName);
        } else if ((arg == "--write-seeds") && (i + 1 < argc)) {
            seedDir = argv[++i];
        } else if ((arg == "--mutations") && (i + 1 < argc)) {
            mutations = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
        } else if ((arg == "--save-failures") && (i + 1 < argc)) {
            failureDir = argv[++i];
        } else if ((arg == "--max-pictures") && (i + 1 < argc)) {
            maxPictures = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--seeds") {
            expect = Expect::Accepted;
        } else if (arg == "--regressions") {
            expect = Expect::AnyStatus;
        } else {
            paths.emplace_back(arg, expect);
        }
    }
    if (codec == VkVaCaptureCodec::Unset) {
        fprintf(stderr,
                "usage: vkva-encode-fuzz-replay --codec h264|h265|av1 [--mutations N] [--save-failures <dir>] [--seeds] [<input or "
                "directory>...] [--regressions] [<input or directory>...]\n"
                "       vkva-encode-fuzz-replay --codec h264|h265|av1 --write-seeds <dir> [--max-pictures N] <capture>...\n");
        return 2;
    }
    if (!seedDir.empty()) {
        std::vector<std::string> captures;
        for (const auto& path : paths) {
            captures.push_back(path.first);
        }
        return WriteSeeds(codec, seedDir, maxPictures, captures);
    }
    RunCounts counts;
    for (const auto& [path, pathExpect] : paths) {
        for (const std::string& file : InputsOf(path)) {
            std::vector<uint8_t> bytes;
            if (!ReadFile(file, &bytes)) {
                fprintf(stderr, "vkva-encode-fuzz-replay: cannot read %s\n", file.c_str());
                return 2;
            }
            const uint64_t hash = VkVaEncodeHash(kVkVaEncodeHashSeed, bytes.data(), bytes.size());
            for (uint32_t m = 0; m <= mutations; m++) {
                const std::vector<uint8_t> input =
                    (m == 0) ? bytes : Mutate(bytes, static_cast<uint32_t>(hash ^ (hash >> 32)) ^ (m * 2654435761u));
                std::string why;
                // A changed copy of a seed is a fuzzer's input: it may be refused.
                if (!RunOne(codec, input.data(), input.size(), (m == 0) ? pathExpect : Expect::AnyStatus, &counts, &why)) {
                    counts.failures++;
                    fprintf(stderr, "vkva-encode-fuzz-replay: %s, mutation %u: %s\n", file.c_str(), m, why.c_str());
                    if (!failureDir.empty()) {
                        const std::string out =
                            failureDir + "/" + file.substr(file.find_last_of('/') + 1) + "-m" + std::to_string(m) + ".fuzz";
                        FILE* f = fopen(out.c_str(), "wb");
                        if (f != nullptr) {
                            fwrite(input.data(), 1, input.size(), f);
                            fclose(f);
                        }
                    }
                }
            }
        }
    }
    printf("vkva-encode-fuzz-replay %s: %llu inputs, %llu pictures, %llu accepted, %llu range failures\n", codecName.c_str(),
           static_cast<unsigned long long>(counts.inputs), static_cast<unsigned long long>(counts.pictures),
           static_cast<unsigned long long>(counts.accepted), static_cast<unsigned long long>(counts.failures));
    // A replay that ran nothing proves nothing: no input is a failure.
    if (counts.inputs == 0) {
        fprintf(stderr, "vkva-encode-fuzz-replay: no input\n");
        return 1;
    }
    return (counts.failures == 0) ? 0 : 1;
}

#endif  // VKVA_FUZZ_CODEC

#endif  // VA_API_SUPPORT
