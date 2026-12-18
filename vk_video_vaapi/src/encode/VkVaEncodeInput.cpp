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

#if VA_API_SUPPORT

#include "VkVaEncodeInput.h"

#include <algorithm>

#include "VkVaAV1Syntax.h"
#include "VkVaEncodeBits.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

// The offsets where a NAL unit begins in an Annex B buffer: at each 00 00 01, one byte earlier for
// a four-byte start code (zero_byte, B.1.1).
std::vector<size_t> NalUnitStarts(const uint8_t* data, size_t size) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 2 < size; i++) {
        if ((data[i] == 0) && (data[i + 1] == 0) && (data[i + 2] == 1)) {
            starts.push_back(((i > 0) && (data[i - 1] == 0)) ? i - 1 : i);
            i += 2;
        }
    }
    return starts;
}

bool SplitNalUnits(const VAEncPackedHeaderParameterBuffer& parameters, const uint8_t* data, size_t size, VkVaUnitSyntax syntax,
                   std::vector<VkVaPackedUnit>* units, std::string* error) {
    const size_t bits = (parameters.bit_length != 0) ? parameters.bit_length : size * 8;
    if (bits > size * 8) {
        *error = "packed header: bit_length is past the end of its data buffer";
        return false;
    }
    const size_t used = (bits + 7) / 8;
    // Without emulation prevention bytes the payload may hold 00 00 01 itself: the buffer is one NAL
    // unit, behind its one start code. With them, no payload does, and the start codes divide it.
    std::vector<size_t> starts = NalUnitStarts(data, used);
    if (!parameters.has_emulation_bytes && !starts.empty()) {
        starts.erase(starts.begin() + 1, starts.end());
    }
    if (starts.empty() || (starts.front() != 0)) {
        *error = "packed header: the data does not begin with a start code";
        return false;
    }
    for (size_t k = 0; k < starts.size(); k++) {
        const size_t begin = starts[k];
        const size_t end = (k + 1 < starts.size()) ? starts[k + 1] : used;
        VkVaPackedUnit unit;
        unit.vaType = parameters.type;
        unit.hasEmulationBytes = (parameters.has_emulation_bytes != 0);
        unit.bytes.assign(data + begin, data + end);
        unit.headerOffset = (unit.bytes[0] == 0 && unit.bytes[1] == 0 && unit.bytes[2] == 0) ? 4 : 3;
        const size_t headerBytes = (syntax == VkVaUnitSyntax::H265) ? 2 : 1;
        if (unit.bytes.size() < unit.headerOffset + headerBytes) {
            *error = "packed header: a NAL unit without its header";
            return false;
        }
        const size_t unitBits = (k + 1 < starts.size()) ? (end - begin) * 8 : bits - begin * 8;
        if (unitBits < (unit.headerOffset + headerBytes) * 8) {
            *error = "packed header: bit_length ends inside a NAL unit header";
            return false;
        }
        unit.headerBits = unitBits - unit.headerOffset * 8;
        const uint8_t* header = unit.bytes.data() + unit.headerOffset;
        if (syntax == VkVaUnitSyntax::H264) {
            unit.nalRefIdc = (header[0] >> 5) & 0x3;
            unit.nalUnitType = header[0] & 0x1f;
        } else {
            unit.nalUnitType = (header[0] >> 1) & 0x3f;
            unit.temporalId = (header[1] & 0x7) ? (header[1] & 0x7) - 1u : 0u;
        }
        units->push_back(std::move(unit));
    }
    return true;
}

// AV1 OBUs (5.3): each header, its extension and its size, then the payload. A unit without a size
// field runs to the end of the buffer.
bool SplitObus(const VAEncPackedHeaderParameterBuffer& parameters, const uint8_t* data, size_t size,
               std::vector<VkVaPackedUnit>* units, std::string* error) {
    const size_t bits = (parameters.bit_length != 0) ? parameters.bit_length : size * 8;
    if (bits > size * 8) {
        *error = "packed header: bit_length is past the end of its data buffer";
        return false;
    }
    const size_t used = (bits + 7) / 8;
    size_t offset = 0;
    while (offset < used) {
        const size_t begin = offset;
        const uint8_t header = data[offset++];
        const bool extension = (header >> 2) & 1u;
        const bool hasSize = (header >> 1) & 1u;
        uint32_t temporalId = 0;
        if (extension) {
            if (offset >= used) {
                *error = "packed header: an OBU ends inside its extension header";
                return false;
            }
            temporalId = data[offset++] >> 5;
        }
        size_t end = used;
        if (hasSize) {
            uint64_t payload = 0;
            if (!VkVaReadObuSize(data, used, (header >> 3) & 0xf, &offset, &payload) || (payload > used - offset)) {
                *error = "packed header: an OBU size past the end of its buffer";
                return false;
            }
            end = offset + static_cast<size_t>(payload);
        }
        VkVaPackedUnit unit;
        unit.vaType = parameters.type;
        unit.hasEmulationBytes = (parameters.has_emulation_bytes != 0);
        unit.bytes.assign(data + begin, data + end);
        unit.headerOffset = 0;
        unit.headerBits = (end == used) ? bits - begin * 8 : (end - begin) * 8;
        unit.nalUnitType = (header >> 3) & 0xf;
        unit.temporalId = temporalId;
        unit.payloadOffset = offset - begin;
        units->push_back(std::move(unit));
        offset = end;
    }
    return true;
}

}  // namespace

bool VkVaUnitPrecedesSlices(VkVaUnitSyntax syntax, uint32_t nalUnitType, size_t index, size_t splice) {
    if (syntax == VkVaUnitSyntax::H264) {
        switch (nalUnitType) {
            case 6:   // SEI
            case 7:   // SPS
            case 8:   // PPS
            case 9:   // access unit delimiter
            case 13:  // SPS extension, after its SPS
            case 14:  // prefix NAL unit, 14 to 18 as the SEI
            case 15:
            case 16:
            case 17:
            case 18:
                return true;
            case 12:  // filler data
                return false;
            default:
                return index < splice;
        }
    }
    if (syntax == VkVaUnitSyntax::H265) {
        if (((nalUnitType >= 32) && (nalUnitType <= 35)) || (nalUnitType == 39) || ((nalUnitType >= 41) && (nalUnitType <= 44)) ||
            ((nalUnitType >= 48) && (nalUnitType <= 55))) {
            return true;  // VPS, SPS, PPS, access unit delimiter, prefix SEI, RSV_NVCL41..44, UNSPEC48..55
        }
        if ((nalUnitType == 38) || (nalUnitType == 40) || ((nalUnitType >= 45) && (nalUnitType <= 47)) || (nalUnitType >= 56)) {
            return false;  // filler data, suffix SEI, RSV_NVCL45..47, UNSPEC56..63
        }
        return index < splice;
    }
    return index < splice;
}

bool VkVaReadObuSize(const uint8_t* data, size_t size, uint32_t obuType, size_t* offset, uint64_t* value) {
    size_t at = *offset;
    uint64_t leb128 = 0;
    bool complete = false;
    for (uint32_t i = 0; (i < 8) && (at < size); i++) {
        const uint8_t byte = data[at++];
        leb128 |= static_cast<uint64_t>(byte & 0x7f) << (7 * i);
        if (!(byte & 0x80)) {
            complete = true;
            break;
        }
    }
    if (complete && (leb128 <= size - at)) {
        *offset = at;
        *value = leb128;
        return true;
    }
    const bool frameHeader = (obuType == kVkVaAV1ObuFrameHeader) || (obuType == kVkVaAV1ObuFrame);
    if (frameHeader && (size - *offset >= 4) &&
        (data[*offset] & data[*offset + 1] & data[*offset + 2] & data[*offset + 3] & 0x80)) {
        uint64_t field = 0;
        for (uint32_t i = 0; i < 4; i++) {
            field |= static_cast<uint64_t>(data[*offset + i] & 0x7f) << (7 * i);
        }
        if (field <= size - (*offset + 4)) {
            *offset += 4;
            *value = field;
            return true;
        }
    }
    if (!complete) {
        return false;
    }
    *offset = at;
    *value = leb128;
    return true;
}

bool VkVaCollectPackedUnits(const VkVaEncodeInput& input, VkVaUnitSyntax syntax, std::vector<VkVaPackedUnit>* units,
                            std::string* error) {
    units->clear();
    bool pending = false;
    VAEncPackedHeaderParameterBuffer parameters = {};
    for (const VkVaEncodeBuffer& buffer : input.buffers) {
        if (buffer.type == VAEncPackedHeaderParameterBufferType) {
            if (!buffer.As(&parameters)) {
                *error = "packed header: a parameter buffer too short for VAEncPackedHeaderParameterBuffer";
                return false;
            }
            pending = true;
        } else if (buffer.type == VAEncPackedHeaderDataBufferType) {
            if (!pending) {
                *error = "packed header: a data buffer without its parameter buffer";
                return false;
            }
            pending = false;
            const bool ok = (syntax == VkVaUnitSyntax::AV1)
                                ? SplitObus(parameters, buffer.data, buffer.Size(), units, error)
                                : SplitNalUnits(parameters, buffer.data, buffer.Size(), syntax, units, error);
            if (!ok) {
                return false;
            }
        }
    }
    return true;
}

std::vector<uint8_t> VkVaUnitRbsp(const VkVaPackedUnit& unit, size_t headerBytes) {
    const size_t headerEnd = unit.headerOffset + headerBytes;
    size_t end = unit.headerOffset + (unit.headerBits + 7) / 8;
    end = std::min(end, unit.bytes.size());
    if (end <= headerEnd) {
        return {};
    }
    return unit.hasEmulationBytes ? VkVaRbspOf(unit.bytes.data() + headerEnd, end - headerEnd)
                                  : std::vector<uint8_t>(unit.bytes.begin() + headerEnd, unit.bytes.begin() + end);
}

std::vector<uint8_t> VkVaStreamBytes(const VkVaPackedUnit& unit, size_t headerBytes) {
    if (unit.hasEmulationBytes) {
        return unit.bytes;
    }
    const size_t payload = unit.headerOffset + headerBytes;
    std::vector<uint8_t> bytes(unit.bytes.begin(), unit.bytes.begin() + payload);
    const std::vector<uint8_t> escaped = VkVaEscapeRbsp(unit.bytes.data() + payload, unit.bytes.size() - payload);
    bytes.insert(bytes.end(), escaped.begin(), escaped.end());
    return bytes;
}

uint64_t VkVaEncodeHash(uint64_t hash, const void* data, size_t size) {
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; i++) {
        hash = (hash ^ bytes[i]) * 0x100000001b3ull;
    }
    return hash;
}

bool VkVaReadDeltaMap(const VkVaEncodeInput& input, const VkVaEncodeConfig& config, VkExtent2D picture, enc::EncodeDeltaMap* map,
                      std::string* error) {
    *map = enc::EncodeDeltaMap();
    const uint32_t rateControl = config.rateControl;
    const size_t header = sizeof(VAEncMiscParameterBuffer);
    const size_t regionsAt = header + sizeof(VAEncMiscParameterBufferROI);
    for (const VkVaEncodeBuffer& buffer : input.buffers) {
        if (buffer.type == VAEncDeltaQpPerBlockBufferType) {
            const size_t bytes = buffer.Size();
            for (const uint32_t block : {16u, 32u, 64u}) {
                const uint32_t columns = (picture.width + block - 1) / block;
                const uint32_t rows = (picture.height + block - 1) / block;
                if ((bytes > 0) && (static_cast<size_t>(columns) * rows == bytes)) {
                    map->blockSize = {block, block};
                    map->blocks = {columns, rows};
                    map->blockDeltas.resize(bytes);
                    memcpy(map->blockDeltas.data(), buffer.data, bytes);
                    break;
                }
            }
            if (map->blockDeltas.empty()) {
                *error = "the delta QP per block buffer fills no grid of 16, 32 or 64-pixel blocks of the picture";
                return false;
            }
            if (!config.deltaMap) {
                *error = "a delta QP per block buffer, and the device codes no quantization delta map";
                return false;
            }
            continue;
        }
        if ((buffer.type != VAEncMiscParameterBufferType) || (buffer.data == nullptr) || (buffer.Size() < header)) {
            continue;
        }
        // The type as its 32 bits, as VkVaMiscAs reads it: a client's value need not be a VAEncMiscParameterType.
        uint32_t type = 0;
        memcpy(&type, buffer.data, sizeof(type));
        if (type != static_cast<uint32_t>(VAEncMiscParameterTypeROI)) {
            continue;
        }
        if (buffer.Size() < regionsAt) {
            *error = "ROI: the buffer is too short for its structure";
            return false;
        }
        VAEncMiscParameterBufferROI roi;
        memcpy(&roi, buffer.data + header, sizeof(roi));
        if (roi.num_roi > (buffer.Size() - regionsAt) / sizeof(VAEncROI)) {
            *error = "ROI: more regions than the buffer holds";
            return false;
        }
        if ((roi.num_roi > 0) && !config.deltaMap) {
            *error = "ROI, and the device codes no quantization delta map";
            return false;
        }
        if ((roi.num_roi > 0) && (rateControl != VA_RC_CQP) && !roi.roi_flags.bits.roi_value_is_qp_delta) {
            *error = "ROI: priorities are not offered, only QP deltas";
            return false;
        }
        const bool bounded = (rateControl != VA_RC_CQP) && (roi.min_delta_qp <= roi.max_delta_qp);
        for (uint32_t i = 0; i < roi.num_roi; i++) {
            VAEncROI region;
            memcpy(&region, buffer.data + regionsAt + i * sizeof(VAEncROI), sizeof(region));
            // The rectangle clipped to the picture; a region outside it is dropped.
            const int64_t x0 = std::max<int64_t>(region.roi_rectangle.x, 0);
            const int64_t y0 = std::max<int64_t>(region.roi_rectangle.y, 0);
            const int64_t x1 =
                std::min<int64_t>(static_cast<int64_t>(region.roi_rectangle.x) + region.roi_rectangle.width, picture.width);
            const int64_t y1 =
                std::min<int64_t>(static_cast<int64_t>(region.roi_rectangle.y) + region.roi_rectangle.height, picture.height);
            if ((x1 <= x0) || (y1 <= y0)) {
                continue;
            }
            enc::EncodeDeltaRegion out;
            out.rect = {{static_cast<int32_t>(x0), static_cast<int32_t>(y0)},
                        {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
            out.delta = bounded ? std::clamp<int32_t>(region.roi_value, roi.min_delta_qp, roi.max_delta_qp) : region.roi_value;
            map->regions.push_back(out);
        }
    }
    return true;
}

bool VkVaTemporalLayers::Dyadic() const {
    if ((count < 2) || (pattern.size() != (1u << (count - 1)))) {
        return false;
    }
    for (size_t i = 0; i < pattern.size(); i++) {
        // Picture i + 1 of the period: its layer is the top layer minus its trailing zero bits.
        uint32_t zeros = 0;
        for (size_t k = i + 1; ((k & 1) == 0) && (zeros < count - 1); k >>= 1) {
            zeros++;
        }
        if (pattern[i] != count - 1 - zeros) {
            return false;
        }
    }
    return true;
}

bool VkVaReadTemporalLayers(const VkVaEncodeInput& input, uint32_t maxLayers, VkVaTemporalLayers* layers, bool* present,
                            std::string* error) {
    *present = false;
    for (const VkVaEncodeBuffer& buffer : input.buffers) {
        VAEncMiscParameterTemporalLayerStructure structure;
        if ((buffer.type != VAEncMiscParameterBufferType) ||
            !VkVaMiscAs(buffer, VAEncMiscParameterTypeTemporalLayerStructure, &structure)) {
            continue;
        }
        if ((structure.number_of_layers == 0) || (structure.number_of_layers > maxLayers)) {
            *error = "a temporal layer structure of " + std::to_string(structure.number_of_layers) + " layers; the device codes " +
                     std::to_string(maxLayers);
            return false;
        }
        if ((structure.periodicity == 0) || (structure.periodicity > 32)) {
            *error = "a temporal layer structure whose period is not 1 to 32 pictures";
            return false;
        }
        VkVaTemporalLayers read;
        read.count = structure.number_of_layers;
        for (uint32_t i = 0; i < structure.periodicity; i++) {
            if (structure.layer_id[i] >= read.count) {
                *error = "a temporal layer structure naming a layer past its count";
                return false;
            }
            read.pattern.push_back(structure.layer_id[i]);
        }
        *layers = std::move(read);
        *present = true;
    }
    return true;
}

bool VkVaReadIntraRefresh(const VkVaEncodeInput& input, VkVaIntraRefreshRequest* request, std::string* error) {
    *request = VkVaIntraRefreshRequest();
    for (const VkVaEncodeBuffer& buffer : input.buffers) {
        VAEncMiscParameterRIR rir;
        if ((buffer.type != VAEncMiscParameterBufferType) || !VkVaMiscAs(buffer, VAEncMiscParameterTypeRIR, &rir)) {
            continue;
        }
        if (rir.rir_flags.bits.enable_rir_column) {
            *error = "rolling intra refresh by columns is not encoded, only by rows";
            return false;
        }
        if (!rir.rir_flags.bits.enable_rir_row) {
            continue;
        }
        if (rir.intra_insert_size == 0) {
            *error = "rolling intra refresh of no rows";
            return false;
        }
        request->rows = true;
        request->location = rir.intra_insertion_location;
        request->size = rir.intra_insert_size;
        request->qpDelta = static_cast<int8_t>(rir.qp_delta_for_inserted_intra);
    }
    return true;
}

bool VkVaRefreshCycle(const VkVaIntraRefreshRequest& request, const VkVaEncodeConfig& config, uint32_t pictureHeight,
                      uint32_t partitionRows, enc::EncodeIntraRefresh* refresh, std::string* error) {
    *refresh = enc::EncodeIntraRefresh();
    if (config.maxIntraRefreshCycle == 0) {
        *error = "rolling intra refresh, and the device offers no intra refresh";
        return false;
    }
    const uint32_t rows = (pictureHeight + 15) / 16;
    if ((request.size == 0) || (request.location >= rows)) {
        *error = "rolling intra refresh: a location past the picture";
        return false;
    }
    uint32_t cycle = std::min((rows + request.size - 1) / request.size, config.maxIntraRefreshCycle);
    if (config.intraRefreshRowHeight != 0) {
        cycle = std::min(cycle, (pictureHeight + config.intraRefreshRowHeight - 1) / config.intraRefreshRowHeight);
    }
    cycle = std::min(cycle, partitionRows);
    if (cycle < 2) {
        *error = "rolling intra refresh: a cycle of fewer than two regions";
        return false;
    }
    refresh->cycleDuration = cycle;
    refresh->index = std::min(static_cast<uint32_t>((static_cast<uint64_t>(request.location) * cycle) / rows), cycle - 1);
    return true;
}

uint32_t VkVaRefreshPartitions(const VkVaEncodeConfig& config, const enc::EncodeIntraRefresh& cycle) {
    return (config.intraRefreshMode == VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR) ? cycle.cycleDuration : 0;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
