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
 * vkva-roi-core-test <capture dir>: the VA core's snapshot of a ROI misc parameter at vaRenderPicture,
 * through the capture driver's entry points (VkVaCaptureDriver.cpp, built into the test), with no libva
 * and no device. An H.264 Main encode context, each picture rendering one ROI buffer:
 *   1. created with the structure and a pointer to its regions (FFmpeg's path);
 *   2. created with no data, then mapped, written and unmapped (libva-utils' path);
 *   3. one buffer rendered for two pictures, its regions changed in between;
 *   4. a null pointer with num_roi 1, and num_roi 257: vaRenderPicture refuses with
 *      VA_STATUS_ERROR_INVALID_PARAMETER;
 *   5. after vaRenderPicture, vaMapBuffer and vaBufferInfo give the client's bytes, size and count;
 *   6. the capture record of each picture holds its regions after the structure, read by offset.
 * And the snapshot of an AV1 segment map (VAEncSegMapBufferAV1), whose map is a pointer too:
 *   7. in an AV1 Profile 0 encode context, a map buffer rendered for two pictures, its map changed in
 *      between: each record holds the map it rendered after the structure; a null map and one of more
 *      than (8192 / 8)^2 bytes are refused;
 *   8. in the H.264 context, a macroblock map buffer is recorded as the client's bytes;
 *   9. a misc parameter of a type no VAEncMiscParameterType names is recorded as the client's bytes.
 */

#if VA_API_SUPPORT

#include <sys/stat.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_enc_av1.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <string>
#include <vector>

#include "VkVaObjects.h"
#include "VkVaTrace.h"

extern "C" VAStatus __vaDriverInit_1_0(VADriverContextP ctx);

using namespace vk::video::vaapi;

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what.c_str());
        g_failures++;
    }
}

// The bytes of a ROI misc parameter buffer as a client creates it: the misc header and the structure.
std::vector<uint8_t> RoiBuffer(uint32_t count, VAEncROI* regions) {
    std::vector<uint8_t> bytes(sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterBufferROI));
    VAEncMiscParameterBuffer misc = {};
    misc.type = VAEncMiscParameterTypeROI;
    memcpy(bytes.data(), &misc, sizeof(misc));
    VAEncMiscParameterBufferROI roi = {};
    roi.num_roi = count;
    roi.roi = regions;
    roi.roi_flags.bits.roi_value_is_qp_delta = 1;
    memcpy(bytes.data() + sizeof(VAEncMiscParameterBuffer), &roi, sizeof(roi));
    return bytes;
}

VAEncROI Region(int16_t x, int16_t y, uint16_t width, uint16_t height, int8_t value) {
    VAEncROI region = {};
    region.roi_rectangle.x = x;
    region.roi_rectangle.y = y;
    region.roi_rectangle.width = width;
    region.roi_rectangle.height = height;
    region.roi_value = value;
    return region;
}

// The regions a recorded ROI buffer holds after its structure, read by offset.
std::vector<VAEncROI> RecordedRegions(const VkVaTraceBuffer& buffer) {
    const size_t offset = sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterBufferROI);
    std::vector<VAEncROI> regions;
    if (buffer.bytes.size() < offset) {
        return regions;
    }
    VAEncMiscParameterBufferROI roi;
    memcpy(&roi, buffer.bytes.data() + sizeof(VAEncMiscParameterBuffer), sizeof(roi));
    const size_t available = (buffer.bytes.size() - offset) / sizeof(VAEncROI);
    for (size_t i = 0; (i < roi.num_roi) && (i < available); i++) {
        VAEncROI region;
        memcpy(&region, buffer.bytes.data() + offset + i * sizeof(VAEncROI), sizeof(region));
        regions.push_back(region);
    }
    return regions;
}

bool Same(const VAEncROI& a, const VAEncROI& b) {
    return (a.roi_rectangle.x == b.roi_rectangle.x) && (a.roi_rectangle.y == b.roi_rectangle.y) &&
           (a.roi_rectangle.width == b.roi_rectangle.width) && (a.roi_rectangle.height == b.roi_rectangle.height) &&
           (a.roi_value == b.roi_value);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: vkva-roi-core-test <capture dir>\n");
        return 2;
    }
    // A directory of this run's own: the capture driver writes one file per display.
    const std::string dir = std::string(argv[1]) + "/roi-" + std::to_string(getpid());
    mkdir(argv[1], 0775);
    if (mkdir(dir.c_str(), 0775) != 0) {
        fprintf(stderr, "cannot create %s\n", dir.c_str());
        return 2;
    }
    setenv("VULKAN_VA_CAPTURE_DIR", dir.c_str(), 1);

    VADriverContext ctx = {};
    VADriverVTable vtable = {};
    ctx.vtable = &vtable;
    if (__vaDriverInit_1_0(&ctx) != VA_STATUS_SUCCESS) {
        fprintf(stderr, "the capture driver did not initialize\n");
        return 2;
    }
    VAConfigAttrib attributes[2] = {{VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420}, {VAConfigAttribRateControl, VA_RC_CQP}};
    VAConfigID config = VA_INVALID_ID;
    VASurfaceID surface = VA_INVALID_SURFACE;
    VAContextID context = VA_INVALID_ID;
    Check(vtable.vaCreateConfig(&ctx, VAProfileH264Main, VAEntrypointEncSlice, attributes, 2, &config) == VA_STATUS_SUCCESS,
          "an H.264 Main encode configuration");
    Check(vtable.vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 352, 288, &surface, 1, nullptr, 0) == VA_STATUS_SUCCESS, "a surface");
    Check(vtable.vaCreateContext(&ctx, config, 352, 288, VA_PROGRESSIVE, &surface, 1, &context) == VA_STATUS_SUCCESS, "a context");
    auto renderIn = [&](VAContextID in, VABufferID id) {
        VAStatus status = vtable.vaBeginPicture(&ctx, in, surface);
        if (status == VA_STATUS_SUCCESS) {
            status = vtable.vaRenderPicture(&ctx, in, &id, 1);
            const VAStatus end = vtable.vaEndPicture(&ctx, in);
            status = (status == VA_STATUS_SUCCESS) ? end : status;
        }
        return status;
    };
    auto render = [&](VABufferID id) { return renderIn(context, id); };
    std::vector<std::vector<VAEncROI>> expected;  // the regions of each picture that renders

    // 1. FFmpeg's path: the structure and its pointer at vaCreateBuffer.
    VAEncROI ffmpeg[2] = {Region(16, 32, 64, 48, -6), Region(200, 100, 32, 32, 4)};
    std::vector<uint8_t> created = RoiBuffer(2, ffmpeg);
    VABufferID first = VA_INVALID_ID;
    Check(vtable.vaCreateBuffer(&ctx, context, VAEncMiscParameterBufferType, static_cast<unsigned>(created.size()), 1,
                                created.data(), &first) == VA_STATUS_SUCCESS,
          "1: a ROI buffer with its regions");
    Check(render(first) == VA_STATUS_SUCCESS, "1: the picture renders it");
    expected.push_back({ffmpeg[0], ffmpeg[1]});
    // 5. The client's buffer is unchanged: its bytes, size and count.
    void* mapped = nullptr;
    Check((vtable.vaMapBuffer(&ctx, first, &mapped) == VA_STATUS_SUCCESS) && (mapped != nullptr) &&
              (memcmp(mapped, created.data(), created.size()) == 0),
          "5: vaMapBuffer gives the client's bytes after render");
    vtable.vaUnmapBuffer(&ctx, first);
    VABufferType type = VAPictureParameterBufferType;
    unsigned int size = 0;
    unsigned int elements = 0;
    Check((vtable.vaBufferInfo(&ctx, first, &type, &size, &elements) == VA_STATUS_SUCCESS) &&
              (type == VAEncMiscParameterBufferType) && (size == created.size()) && (elements == 1),
          "5: vaBufferInfo gives the client's size and count after render");

    // 2. libva-utils' path: created empty, then mapped and written.
    VAEncROI written[1] = {Region(0, 0, 352, 16, -10)};
    VABufferID second = VA_INVALID_ID;
    Check(vtable.vaCreateBuffer(&ctx, context, VAEncMiscParameterBufferType, static_cast<unsigned>(created.size()), 1, nullptr,
                                &second) == VA_STATUS_SUCCESS,
          "2: a ROI buffer created empty");
    mapped = nullptr;
    if ((vtable.vaMapBuffer(&ctx, second, &mapped) == VA_STATUS_SUCCESS) && mapped) {
        const std::vector<uint8_t> bytes = RoiBuffer(1, written);
        memcpy(mapped, bytes.data(), bytes.size());
        vtable.vaUnmapBuffer(&ctx, second);
    }
    Check(render(second) == VA_STATUS_SUCCESS, "2: the picture renders the mapped and written buffer");
    expected.push_back({written[0]});

    // 3. One buffer for two pictures: each picture takes the regions the pointer names at its render.
    Check(render(first) == VA_STATUS_SUCCESS, "3: the first buffer rendered again");
    expected.push_back({ffmpeg[0], ffmpeg[1]});
    ffmpeg[0] = Region(48, 48, 96, 96, 3);
    Check(render(first) == VA_STATUS_SUCCESS, "3: the first buffer rendered with its first region changed");
    expected.push_back({ffmpeg[0], ffmpeg[1]});

    // 4. Refusals at render: no pointer, and more than 256 regions.
    std::vector<uint8_t> null = RoiBuffer(1, nullptr);
    VABufferID nullBuffer = VA_INVALID_ID;
    vtable.vaCreateBuffer(&ctx, context, VAEncMiscParameterBufferType, static_cast<unsigned>(null.size()), 1, null.data(),
                          &nullBuffer);
    Check(render(nullBuffer) == VA_STATUS_ERROR_INVALID_PARAMETER, "4: a ROI without a pointer is refused at render");
    std::vector<VAEncROI> many(257, Region(0, 0, 16, 16, 1));
    std::vector<uint8_t> tooMany = RoiBuffer(257, many.data());
    VABufferID manyBuffer = VA_INVALID_ID;
    vtable.vaCreateBuffer(&ctx, context, VAEncMiscParameterBufferType, static_cast<unsigned>(tooMany.size()), 1, tooMany.data(),
                          &manyBuffer);
    Check(render(manyBuffer) == VA_STATUS_ERROR_INVALID_PARAMETER, "4: 257 regions are refused at render");

    // 7. An AV1 context's segment map: each picture takes the map the pointer names at its render.
    VAConfigID av1Config = VA_INVALID_ID;
    VAContextID av1Context = VA_INVALID_ID;
    Check(vtable.vaCreateConfig(&ctx, VAProfileAV1Profile0, VAEntrypointEncSlice, attributes, 2, &av1Config) == VA_STATUS_SUCCESS,
          "7: an AV1 Profile 0 encode configuration");
    Check(vtable.vaCreateContext(&ctx, av1Config, 352, 288, VA_PROGRESSIVE, &surface, 1, &av1Context) == VA_STATUS_SUCCESS,
          "7: an AV1 context");
    std::vector<uint8_t> segments(20);
    for (size_t i = 0; i < segments.size(); i++) {
        segments[i] = static_cast<uint8_t>(i % 8);
    }
    VAEncSegMapBufferAV1 map = {};
    map.segmentMapDataSize = static_cast<uint32_t>(segments.size());
    map.pSegmentMap = segments.data();
    VABufferID mapBuffer = VA_INVALID_ID;
    Check(vtable.vaCreateBuffer(&ctx, av1Context, VAEncMacroblockMapBufferType, sizeof(map), 1, &map, &mapBuffer) ==
              VA_STATUS_SUCCESS,
          "7: a segment map buffer");
    std::vector<std::vector<uint8_t>> expectedMaps;
    Check(renderIn(av1Context, mapBuffer) == VA_STATUS_SUCCESS, "7: the picture renders the segment map");
    expectedMaps.push_back(segments);
    segments[0] = 7;
    segments[19] = 0;
    Check(renderIn(av1Context, mapBuffer) == VA_STATUS_SUCCESS, "7: the segment map rendered again, changed");
    expectedMaps.push_back(segments);
    VAEncSegMapBufferAV1 nullMap = {};
    nullMap.segmentMapDataSize = 4;
    VABufferID nullMapBuffer = VA_INVALID_ID;
    vtable.vaCreateBuffer(&ctx, av1Context, VAEncMacroblockMapBufferType, sizeof(nullMap), 1, &nullMap, &nullMapBuffer);
    Check(renderIn(av1Context, nullMapBuffer) == VA_STATUS_ERROR_INVALID_PARAMETER,
          "7: a segment map without a pointer is refused");
    std::vector<uint8_t> huge((8192 / 8) * (8192 / 8) + 1);
    VAEncSegMapBufferAV1 hugeMap = {};
    hugeMap.segmentMapDataSize = static_cast<uint32_t>(huge.size());
    hugeMap.pSegmentMap = huge.data();
    VABufferID hugeMapBuffer = VA_INVALID_ID;
    vtable.vaCreateBuffer(&ctx, av1Context, VAEncMacroblockMapBufferType, sizeof(hugeMap), 1, &hugeMap, &hugeMapBuffer);
    Check(renderIn(av1Context, hugeMapBuffer) == VA_STATUS_ERROR_INVALID_PARAMETER,
          "7: a segment map of more than one byte per 8x8 block of 8192x8192 is refused");

    // 8. The H.264 context's macroblock map buffer: the client's bytes.
    uint8_t macroblocks[16];
    for (uint8_t i = 0; i < 16; i++) {
        macroblocks[i] = static_cast<uint8_t>(i + 1);
    }
    VABufferID mbBuffer = VA_INVALID_ID;
    vtable.vaCreateBuffer(&ctx, context, VAEncMacroblockMapBufferType, sizeof(macroblocks), 1, macroblocks, &mbBuffer);
    Check(render(mbBuffer) == VA_STATUS_SUCCESS, "8: the H.264 picture renders a macroblock map buffer");

    // 9. A misc parameter of a type VA does not name: the client's bytes.
    std::vector<uint8_t> unknown = created;
    const uint32_t unknownType = 255;
    memcpy(unknown.data(), &unknownType, sizeof(unknownType));
    VABufferID unknownBuffer = VA_INVALID_ID;
    vtable.vaCreateBuffer(&ctx, context, VAEncMiscParameterBufferType, static_cast<unsigned>(unknown.size()), 1, unknown.data(),
                          &unknownBuffer);
    Check(render(unknownBuffer) == VA_STATUS_SUCCESS, "9: the picture renders a misc parameter of type 255");

    vtable.vaDestroyBuffer(&ctx, mapBuffer);
    vtable.vaDestroyBuffer(&ctx, nullMapBuffer);
    vtable.vaDestroyBuffer(&ctx, hugeMapBuffer);
    vtable.vaDestroyBuffer(&ctx, mbBuffer);
    vtable.vaDestroyBuffer(&ctx, unknownBuffer);
    vtable.vaDestroyContext(&ctx, av1Context);
    vtable.vaDestroyConfig(&ctx, av1Config);
    vtable.vaDestroyBuffer(&ctx, first);
    vtable.vaDestroyBuffer(&ctx, second);
    vtable.vaDestroyBuffer(&ctx, nullBuffer);
    vtable.vaDestroyBuffer(&ctx, manyBuffer);
    vtable.vaDestroyContext(&ctx, context);
    vtable.vaDestroySurfaces(&ctx, &surface, 1);
    vtable.vaDestroyConfig(&ctx, config);
    vtable.vaTerminate(&ctx);

    // 6. The capture: each picture that rendered a ROI buffer holds its regions; 7, 8, 9: the other buffers.
    std::vector<std::vector<VAEncROI>> recorded;
    std::vector<std::vector<uint8_t>> recordedMaps;
    std::vector<std::vector<uint8_t>> recordedMacroblocks;
    std::vector<std::vector<uint8_t>> recordedUnknown;
    if (DIR* d = opendir(dir.c_str())) {
        while (const dirent* entry = readdir(d)) {
            const std::string name = entry->d_name;
            if (name.find(".vkvatrace") == std::string::npos) {
                continue;
            }
            VkVaTraceReader reader;
            std::string error;
            if (!reader.Open(dir + "/" + name, &error)) {
                continue;
            }
            VkVaTraceRecord record;
            while (reader.Next(&record, &error)) {
                if (record.kind != VkVaTraceKind::Picture) {
                    continue;
                }
                for (const VkVaTraceBuffer& buffer : record.buffers) {
                    uint32_t miscType = 0;
                    if (buffer.bytes.size() >= sizeof(miscType)) {
                        memcpy(&miscType, buffer.bytes.data(), sizeof(miscType));
                    }
                    if ((buffer.type == VAEncMiscParameterBufferType) && (miscType == VAEncMiscParameterTypeROI)) {
                        recorded.push_back(RecordedRegions(buffer));
                    } else if (buffer.type == VAEncMiscParameterBufferType) {
                        recordedUnknown.push_back(buffer.bytes);
                    } else if ((buffer.type == VAEncMacroblockMapBufferType) && (record.id == av1Context) &&
                               (buffer.bytes.size() >= kSegmentMapSnapshotHeaderBytes)) {
                        recordedMaps.emplace_back(buffer.bytes.begin() + kSegmentMapSnapshotHeaderBytes, buffer.bytes.end());
                    } else if (buffer.type == VAEncMacroblockMapBufferType) {
                        recordedMacroblocks.push_back(buffer.bytes);
                    }
                }
            }
        }
        closedir(d);
    }
    // The refused pictures end too (vaEndPicture after a failed vaRenderPicture) with no ROI buffer.
    Check(recorded.size() == expected.size(), "6: one recorded ROI buffer per rendered picture (" +
                                                  std::to_string(recorded.size()) + " of " + std::to_string(expected.size()) + ")");
    for (size_t i = 0; (i < recorded.size()) && (i < expected.size()); i++) {
        bool same = recorded[i].size() == expected[i].size();
        for (size_t r = 0; same && (r < expected[i].size()); r++) {
            same = Same(recorded[i][r], expected[i][r]);
        }
        Check(same, "6: picture " + std::to_string(i) + "'s recorded regions are those it rendered");
    }
    Check(recordedMaps == expectedMaps, "7: each AV1 picture's record holds the segment map it rendered, after the structure (" +
                                            std::to_string(recordedMaps.size()) + " maps)");
    Check((recordedMacroblocks.size() == 1) &&
              (recordedMacroblocks.front() == std::vector<uint8_t>(macroblocks, macroblocks + sizeof(macroblocks))),
          "8: the H.264 macroblock map is recorded as the client's bytes");
    Check((recordedUnknown.size() == 1) && (recordedUnknown.front() == unknown),
          "9: the misc parameter of type 255 is recorded as the client's bytes");

    if (g_failures) {
        fprintf(stderr, "vkva-roi-core-test: %d failures; the capture is in %s\n", g_failures, dir.c_str());
        return 1;
    }
    // A run that passes leaves nothing behind: its capture files, then its directory.
    if (DIR* d = opendir(dir.c_str())) {
        while (const dirent* entry = readdir(d)) {
            const std::string name = entry->d_name;
            if (name.find(".vkvatrace") != std::string::npos) {
                unlink((dir + "/" + name).c_str());
            }
        }
        closedir(d);
    }
    rmdir(dir.c_str());
    printf("vkva-roi-core-test: passed\n");
    return 0;
}

#endif  // VA_API_SUPPORT
