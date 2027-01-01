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
 * VkVideoEncodeDeltaMap.h: the texels of a quantization delta map, from a packet's EncodeDeltaMap.
 *
 * A quantization delta map has one texel per quantizationMapTexelSize pixels of the picture, and the
 * picture's map is ceil(codedExtent / texel size) texels (VUID-vkCmdEncodeVideoKHR-pNext-10316). Each
 * texel takes:
 *  - the mean of the deltas of the packet's blocks it covers, within the picture, rounded half away from
 *    zero, when the packet has blocks: the delta of the one block that holds it when blocks are no smaller
 *    than texels, and the weight of finer blocks (an AV1 segment map of 8-pixel blocks) otherwise;
 *  - plus the delta of the packet's first region that overlaps the texel: a region covers every texel
 *    it touches, as a region of interest covers the coding blocks it touches, and where regions overlap
 *    the first one wins;
 * clamped to the device's delta range: a delta outside it leaves the block's quantizer undefined.
 *
 * The map image is one of the signed formats a device may list for quantization delta maps: R8_SINT,
 * R16_SINT or R32_SINT, each texel one delta at the format's width (WriteDeltaMapRow).
 */

#ifndef VK_VIDEO_ENCODE_DELTA_MAP_H_
#define VK_VIDEO_ENCODE_DELTA_MAP_H_

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "vkvideo_encoder/VkVideoEncodePacket.h"

namespace vk {
namespace video {
namespace enc {

// The bytes of one texel of a delta map format: 1, 2 or 4 for R8_SINT, R16_SINT and R32_SINT; 0 for a
// format the maps are not written in.
inline uint32_t DeltaMapTexelBytes(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R8_SINT:
            return 1;
        case VK_FORMAT_R16_SINT:
            return 2;
        case VK_FORMAT_R32_SINT:
            return 4;
        default:
            return 0;
    }
}

// The deltas of the map of a picture of extent picture, mapExtent.width per row, row by row, within
// [minDelta, maxDelta].
inline std::vector<int32_t> DeltaMapValues(const EncodeDeltaMap& map, VkExtent2D picture, VkExtent2D texel, VkExtent2D mapExtent,
                                           int32_t minDelta, int32_t maxDelta) {
    const size_t count = static_cast<size_t>(mapExtent.width) * mapExtent.height;
    std::vector<int32_t> deltas(count, 0);
    if ((texel.width == 0) || (texel.height == 0) || (picture.width == 0) || (picture.height == 0)) {
        return deltas;
    }
    const bool blocks = (map.blockSize.width != 0) && (map.blockSize.height != 0) && (map.blocks.width != 0) &&
                        (map.blocks.height != 0) &&
                        (map.blockDeltas.size() == static_cast<size_t>(map.blocks.width) * map.blocks.height);
    if (blocks) {
        for (uint32_t y = 0; y < mapExtent.height; y++) {
            // The texel's pixels within the picture, and the blocks that hold them.
            const uint32_t top = std::min(y * texel.height, picture.height - 1);
            const uint32_t bottom = std::min((y + 1) * texel.height, picture.height) - 1;
            const uint32_t firstRow = std::min(top / map.blockSize.height, map.blocks.height - 1);
            const uint32_t lastRow = std::min(std::max(bottom, top) / map.blockSize.height, map.blocks.height - 1);
            for (uint32_t x = 0; x < mapExtent.width; x++) {
                const uint32_t left = std::min(x * texel.width, picture.width - 1);
                const uint32_t right = std::min((x + 1) * texel.width, picture.width) - 1;
                const uint32_t firstColumn = std::min(left / map.blockSize.width, map.blocks.width - 1);
                const uint32_t lastColumn = std::min(std::max(right, left) / map.blockSize.width, map.blocks.width - 1);
                int64_t sum = 0;
                int64_t count = 0;
                for (uint32_t row = firstRow; row <= lastRow; row++) {
                    for (uint32_t column = firstColumn; column <= lastColumn; column++) {
                        sum += map.blockDeltas[static_cast<size_t>(row) * map.blocks.width + column];
                        count++;
                    }
                }
                deltas[static_cast<size_t>(y) * mapExtent.width + x] =
                    static_cast<int32_t>((sum >= 0) ? (2 * sum + count) / (2 * count) : -((-2 * sum + count) / (2 * count)));
            }
        }
    }
    std::vector<bool> covered(count, false);
    for (const EncodeDeltaRegion& region : map.regions) {
        if ((region.rect.offset.x < 0) || (region.rect.offset.y < 0) || (region.rect.extent.width == 0) ||
            (region.rect.extent.height == 0)) {
            continue;
        }
        const uint64_t x0 = static_cast<uint64_t>(region.rect.offset.x);
        const uint64_t y0 = static_cast<uint64_t>(region.rect.offset.y);
        const uint64_t x1 = x0 + region.rect.extent.width;
        const uint64_t y1 = y0 + region.rect.extent.height;
        const uint64_t firstColumn = x0 / texel.width;
        const uint64_t firstRow = y0 / texel.height;
        const uint64_t endColumn = std::min<uint64_t>((x1 + texel.width - 1) / texel.width, mapExtent.width);
        const uint64_t endRow = std::min<uint64_t>((y1 + texel.height - 1) / texel.height, mapExtent.height);
        for (uint64_t y = firstRow; y < endRow; y++) {
            for (uint64_t x = firstColumn; x < endColumn; x++) {
                const size_t i = static_cast<size_t>(y * mapExtent.width + x);
                if (!covered[i]) {
                    covered[i] = true;
                    deltas[i] += region.delta;
                }
            }
        }
    }
    for (int32_t& delta : deltas) {
        delta = std::clamp(delta, minDelta, std::max(minDelta, maxDelta));
    }
    return deltas;
}

// The texels of an R8_SINT map: DeltaMapValues within the format's range as well.
inline std::vector<int8_t> DeltaMapTexels(const EncodeDeltaMap& map, VkExtent2D picture, VkExtent2D texel, VkExtent2D mapExtent,
                                          int32_t minDelta, int32_t maxDelta) {
    const std::vector<int32_t> deltas =
        DeltaMapValues(map, picture, texel, mapExtent, std::max(minDelta, -128), std::min(maxDelta, 127));
    std::vector<int8_t> texels(deltas.size());
    for (size_t i = 0; i < deltas.size(); i++) {
        texels[i] = static_cast<int8_t>(std::clamp(deltas[i], -128, 127));
    }
    return texels;
}

// Writes count deltas as texels of format (DeltaMapTexelBytes bytes each, in the host's byte order, which
// a host-visible linear image takes), each within the format's range. A format of 0 bytes writes nothing.
inline void WriteDeltaMapRow(const int32_t* deltas, uint32_t count, VkFormat format, uint8_t* out) {
    const uint32_t bytes = DeltaMapTexelBytes(format);
    for (uint32_t i = 0; i < count; i++) {
        uint8_t* texel = out + static_cast<size_t>(i) * bytes;
        if (bytes == 1) {
            const int8_t v = static_cast<int8_t>(std::clamp(deltas[i], -128, 127));
            memcpy(texel, &v, sizeof(v));
        } else if (bytes == 2) {
            const int16_t v = static_cast<int16_t>(std::clamp(deltas[i], -32768, 32767));
            memcpy(texel, &v, sizeof(v));
        } else if (bytes == 4) {
            memcpy(texel, &deltas[i], sizeof(int32_t));
        }
    }
}

}  // namespace enc
}  // namespace video
}  // namespace vk

#endif  // VK_VIDEO_ENCODE_DELTA_MAP_H_
