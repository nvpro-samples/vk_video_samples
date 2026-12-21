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
 * vkva-trace-test [dir]: the capture format, device-free. Every record kind survives a write and a
 * read unchanged; a truncated file and a damaged record are reported as such, never read as data.
 * The file is written into dir, or the current directory.
 */

#if VA_API_SUPPORT

#include <unistd.h>

#include <cstdio>
#include <string>

#include "VkVaTrace.h"

using namespace vk::video::vaapi;

namespace {

int g_failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

bool Same(const VkVaTraceRecord& a, const VkVaTraceRecord& b) {
    if (a.kind != b.kind || a.id != b.id || a.configId != b.configId || a.profile != b.profile || a.entrypoint != b.entrypoint ||
        a.rtFormat != b.rtFormat || a.fourcc != b.fourcc || a.width != b.width || a.height != b.height || a.flags != b.flags ||
        a.ids != b.ids || a.attributes != b.attributes || a.target != b.target || a.pictureIndex != b.pictureIndex ||
        a.text != b.text || a.contextId != b.contextId || a.size != b.size || a.hash != b.hash ||
        a.buffers.size() != b.buffers.size()) {
        return false;
    }
    for (size_t i = 0; i < a.buffers.size(); i++) {
        const VkVaTraceBuffer& x = a.buffers[i];
        const VkVaTraceBuffer& y = b.buffers[i];
        if (x.id != y.id || x.type != y.type || x.elementSize != y.elementSize || x.numElements != y.numElements ||
            x.bytes != y.bytes) {
            return false;
        }
    }
    return true;
}

std::vector<VkVaTraceRecord> SampleRecords() {
    std::vector<VkVaTraceRecord> records;
    VkVaTraceRecord r;

    r = VkVaTraceRecord();
    r.kind = VkVaTraceKind::Comment;
    r.text = "odd length";  // 10 bytes: padded to 12
    records.push_back(r);

    r = VkVaTraceRecord();
    r.kind = VkVaTraceKind::Config;
    r.id = 0x10000001;
    r.profile = 7;
    r.entrypoint = 1;
    r.rtFormat = 1;
    r.attributes = {{0, 1}, {6, 1}, {18, 4096}};
    records.push_back(r);

    r = VkVaTraceRecord();
    r.kind = VkVaTraceKind::Surfaces;
    r.rtFormat = 0x100;
    r.fourcc = 0x30313050;
    r.width = 1920;
    r.height = 1080;
    r.ids = {0x30000001, 0x30000002, 0x30000003};
    records.push_back(r);

    r = VkVaTraceRecord();
    r.kind = VkVaTraceKind::Context;
    r.id = 0x20000001;
    r.configId = 0x10000001;
    r.profile = -1;  // VAProfileNone
    r.entrypoint = 10;
    r.width = 1920;
    r.height = 1080;
    r.flags = 1;
    r.ids = {0x30000001};
    records.push_back(r);

    r = VkVaTraceRecord();
    r.kind = VkVaTraceKind::Picture;
    r.id = 0x20000001;
    r.target = 0x30000002;
    r.pictureIndex = 41;
    for (uint32_t size : {672u, 3u, 0u, 4097u}) {
        VkVaTraceBuffer b;
        b.id = 0x40000000 + size;
        b.type = size % 5;
        b.elementSize = size;
        b.numElements = 1;
        for (uint32_t i = 0; i < size; i++) {
            b.bytes.push_back(static_cast<uint8_t>(i * 7 + size));
        }
        r.buffers.push_back(b);
    }
    VkVaTraceBuffer elements;  // several elements of one size, as slice parameters come
    elements.id = 0x40000100;
    elements.type = 2;
    elements.elementSize = 6;
    elements.numElements = 3;
    elements.bytes = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18};
    r.buffers.push_back(elements);
    records.push_back(r);

    r = VkVaTraceRecord();
    r.kind = VkVaTraceKind::DestroySurfaces;
    r.ids = {0x30000003};
    records.push_back(r);

    r = VkVaTraceRecord();
    r.kind = VkVaTraceKind::CodedBuffer;
    r.id = 0x40000200;
    r.contextId = 0x20000001;
    r.size = 3133440;
    records.push_back(r);

    r = VkVaTraceRecord();
    r.kind = VkVaTraceKind::Upload;
    r.target = 0x30000002;
    r.fourcc = 0x3231564e;  // NV12
    r.width = 352;
    r.height = 288;
    // Both halves of the hash differ, so a swapped or dropped half reads back different.
    const uint8_t plane[] = {16, 128, 235};
    r.hash = VkVaTraceHash64(kVkVaTraceHashSeed, plane, sizeof(plane));
    records.push_back(r);

    r = VkVaTraceRecord();
    r.kind = VkVaTraceKind::DestroyContext;
    r.id = 0x20000001;
    records.push_back(r);
    return records;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string dir = (argc > 1) ? argv[1] : ".";
    const std::string path = dir + "/vkva-trace-test-" + std::to_string(getpid()) + ".vkvatrace";
    const std::vector<VkVaTraceRecord> records = SampleRecords();

    {
        VkVaTraceWriter writer;
        Check(writer.Open(path), "the writer creates the file");
        for (const VkVaTraceRecord& record : records) {
            writer.Write(record);
        }
    }

    // Whole file: every record back, unchanged, then a clean end.
    {
        VkVaTraceReader reader;
        std::string error;
        Check(reader.Open(path, &error), "the reader opens the file");
        VkVaTraceRecord record;
        size_t n = 0;
        while (reader.Next(&record, &error)) {
            Check(n < records.size() && Same(record, records[n]), "a record reads back unchanged");
            n++;
        }
        Check(error.empty(), "the file ends cleanly");
        Check(n == records.size(), "every record is read");
    }

    // Truncated inside the picture record: the records before it read, then an error.
    {
        FILE* file = fopen(path.c_str(), "rb");
        std::vector<uint8_t> bytes;
        int c;
        while ((c = fgetc(file)) != EOF) {
            bytes.push_back(static_cast<uint8_t>(c));
        }
        fclose(file);
        const std::string cut = path + ".cut";
        file = fopen(cut.c_str(), "wb");
        fwrite(bytes.data(), 1, bytes.size() - 100, file);
        fclose(file);

        VkVaTraceReader reader;
        std::string error;
        Check(reader.Open(cut, &error), "the reader opens a truncated file");
        VkVaTraceRecord record;
        size_t n = 0;
        while (reader.Next(&record, &error)) {
            n++;
        }
        Check(!error.empty(), "a truncated file is an error, not an end");
        Check(n < records.size(), "the truncated record is not returned");
        unlink(cut.c_str());
    }

    // A buffer whose byte count disagrees with its element size and count is damaged.
    {
        VkVaTraceRecord picture = records[4];
        picture.buffers[0].numElements = 2;
        const std::vector<uint8_t> payload = VkVaTraceEncode(picture);
        VkVaTraceRecord decoded;
        std::string error;
        Check(!VkVaTraceDecode(VkVaTraceKind::Picture, payload, &decoded, &error), "an inconsistent buffer is refused");
        Check(!VkVaTraceDecode(static_cast<VkVaTraceKind>(99), payload, &decoded, &error), "an unknown kind is refused");
    }

    unlink(path.c_str());
    if (g_failures) {
        fprintf(stderr, "vkva-trace-test: %d failures\n", g_failures);
        return 1;
    }
    printf("vkva-trace-test: passed\n");
    return 0;
}

#endif  // VA_API_SUPPORT
