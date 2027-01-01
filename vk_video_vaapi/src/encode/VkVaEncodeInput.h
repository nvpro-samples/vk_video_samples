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
 * VkVaEncodeInput.h: what an encode translator reads of one VA picture, and the packed units in it.
 *
 * The driver core's picture record and a capture's picture both become a VkVaEncodeInput: the input
 * surface and the buffers in call order. The configuration says which packed header types the
 * application writes (VAConfigAttribEncPackedHeaders) and which rate-control mode it chose.
 *
 * VkVaCollectPackedUnits splits the packed headers of a picture into units: each H.264 or H.265
 * VAEncPackedHeaderDataBufferType buffer into its NAL units, each AV1 one into its OBUs, in the order
 * the application rendered them, which libva asks to be bitstream order. An H.264 or H.265 buffer
 * without emulation prevention bytes (has_emulation_bytes 0, as Chromium writes them) is one NAL
 * unit: its payload may contain a start code pattern. FFmpeg writes them with the bytes, several NAL
 * units to a buffer.
 */

#ifndef VK_VA_ENCODE_INPUT_H_
#define VK_VA_ENCODE_INPUT_H_

#if VA_API_SUPPORT

#include <va/va.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "vkvideo_encoder/VkVideoEncodePacket.h"

namespace vk {
namespace video {
namespace vaapi {

struct VkVaEncodeBuffer {
    uint32_t type = 0;  // VABufferType
    uint32_t elementSize = 0;
    uint32_t numElements = 0;
    const uint8_t* data = nullptr;  // elementSize * numElements bytes

    size_t Size() const { return static_cast<size_t>(elementSize) * numElements; }

    // The buffer's first element as T, when the buffer holds one; false when it is too short.
    template <typename T>
    bool As(T* out) const {
        if ((data == nullptr) || (elementSize < sizeof(T)) || (numElements == 0)) {
            return false;
        }
        memcpy(out, data, sizeof(T));
        return true;
    }
};

// The configuration of an encode context, as the translator needs it.
struct VkVaEncodeConfig {
    VAProfile profile = VAProfileNone;
    VAEntrypoint entrypoint = VAEntrypointEncSlice;
    uint32_t rtFormat = VA_RT_FORMAT_YUV420;
    uint32_t rateControl = VA_RC_CQP;  // one VA_RC_* bit
    uint32_t packedHeaders = 0;        // VA_ENC_PACKED_HEADER_* bits the application writes
    uint32_t qualityLevels = 1;        // VAConfigAttribEncQualityRange
    uint32_t width = 0;                // vaCreateContext
    uint32_t height = 0;
    // What the device's encode of the configuration takes (enc::EncodeConfiguration): quantization delta
    // maps, and intra refresh with its mode (per picture partition or by rows of blocks), its longest
    // cycle (0: none) and, per picture partition, the height of the codec's largest coding block, whose
    // rows bound a cycle (0: no bound).
    bool deltaMap = false;
    VkVideoEncodeIntraRefreshModeFlagBitsKHR intraRefreshMode = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_NONE_KHR;
    uint32_t maxIntraRefreshCycle = 0;
    uint32_t intraRefreshRowHeight = 0;
    // H.264: the implementation codes CABAC at the configuration's chroma subsampling (VkVaH264CodesCabac).
    bool h264Cabac = true;
    // H.265: the least max_transform_hierarchy_depth_inter and _intra of the SPS handed to the
    // implementation (VkVaH265MinTransformDepth), within the range the SPS's block sizes allow; 0 keeps
    // the SPS's depths.
    uint32_t h265MinTransformDepth = 0;
    // H.265: the most slice segments of a picture (VkVaH265MaxSliceSegments); a picture of more is refused.
    // 0 checks nothing.
    uint32_t h265MaxSliceSegments = 0;
    // The rate control layers the client's configuration asks for: VAConfigAttribEncRateControlExt's
    // num_temporal_layers_minus1 + 1 with temporal_layer_bitrate_control_flag, else 1.
    uint32_t rateControlLayers = 1;
    // The temporal layers the device codes for the codec (H.264 maxTemporalLayerCount, H.265
    // maxSubLayerCount): a picture's layer is below it.
    uint32_t maxTemporalLayers = 1;
    // H.265: the CTB and transform block sizes the device codes (VkVideoEncodeH265CapabilitiesKHR ctbSizes,
    // transformBlockSizes); an SPS of other sizes is refused. 0 checks nothing.
    VkVideoEncodeH265CtbSizeFlagsKHR h265CtbSizes = 0;
    VkVideoEncodeH265TransformBlockSizeFlagsKHR h265TransformBlockSizes = 0;
};

struct VkVaEncodeInput {
    VASurfaceID input = VA_INVALID_SURFACE;
    std::vector<VkVaEncodeBuffer> buffers;  // in call order
};

// A packed unit: one NAL unit (H.264, H.265) or OBU (AV1) of a packed header buffer.
struct VkVaPackedUnit {
    uint32_t vaType = 0;  // the VAEncPackedHeaderParameterBuffer type of its buffer
    bool hasEmulationBytes = false;
    // The unit as the application wrote it, an H.264 or H.265 start code included.
    std::vector<uint8_t> bytes;
    // The offset of the NAL unit header (after the start code), or of the OBU header.
    size_t headerOffset = 0;
    // The unit's length in bits from its header: bit_length for a buffer's last unit, which may end
    // inside a byte (a packed slice header), whole bytes for the others.
    size_t headerBits = 0;
    uint32_t nalUnitType = 0;  // H.264 nal_unit_type, H.265 nal_unit_type, AV1 obu_type
    uint32_t nalRefIdc = 0;    // H.264
    uint32_t temporalId = 0;   // H.265 nuh_temporal_id_plus1 - 1
    // AV1: the offset of the OBU's payload, after its header, extension and obu_size, which run to
    // the end of bytes.
    size_t payloadOffset = 0;
};

enum class VkVaUnitSyntax { H264, H265, AV1 };

// Whether a picture's non-VCL packed unit goes before its slices. Clients do not all send their packed
// headers in stream order (Chromium sends its packed slice header before its SPS and PPS), so the
// unit's type places it where H.264 (7.4.1.2.3) and H.265 (7.4.2.4.4) allow it in an access unit:
// parameter sets, access unit delimiters, prefix SEI and the types that share their rule go before
// the slices; filler data, suffix SEI and the types that share their rule after them. Any other unit
// (end of sequence, end of stream) keeps its place against the first packed slice header, the unit
// at index splice (units.size() without one).
bool VkVaUnitPrecedesSlices(VkVaUnitSyntax syntax, uint32_t nalUnitType, size_t index, size_t splice);

// An AV1 OBU's obu_size (leb128(), 4.10.5, up to eight bytes) at data[*offset], with *offset moved past
// the field. The size field of a frame header or frame OBU (obuType 3 or 6) may instead be the four
// bytes VA's packed frame header holds for the driver to rewrite (va_enc_av1.h,
// byte_offset_frame_hdr_obu_size), which Chromium writes with the continuation bit set on all four: when
// leb128() reads a size past the end of the data and the first four bytes all continue, the field is
// those four bytes. A size that fits after four bytes never fits after a longer field, so the two
// readings never both fit. false for a field past the end of the data or longer than eight bytes.
bool VkVaReadObuSize(const uint8_t* data, size_t size, uint32_t obuType, size_t* offset, uint64_t* value);

// The picture's packed units. false, with a reason, for a data buffer with no parameter buffer
// before it, a unit without a start code (H.264, H.265) or a truncated OBU (AV1).
bool VkVaCollectPackedUnits(const VkVaEncodeInput& input, VkVaUnitSyntax syntax, std::vector<VkVaPackedUnit>* units,
                            std::string* error);

// The RBSP of an H.264 or H.265 packed unit after its NAL unit header (headerBytes: 1 for H.264, 2 for
// H.265), to the unit's bit length.
std::vector<uint8_t> VkVaUnitRbsp(const VkVaPackedUnit& unit, size_t headerBytes);

// An H.264 or H.265 unit's bytes as they go into the stream: with emulation prevention, which the
// client leaves to the driver when it says it wrote none.
std::vector<uint8_t> VkVaStreamBytes(const VkVaPackedUnit& unit, size_t headerBytes);

// The key of a context's n-th reconstructed picture (enc::PictureKey): unique among its pictures for
// 2^31 - 1 pictures, outside the driver's surface id range, never enc::NoPicture.
inline uint32_t VkVaPictureKey(uint32_t n) { return 0x80000000u | (n % 0x7fffffffu); }

// FNV-1a 64 over bytes, continuing from hash: the identity of what a parameter set was read from.
constexpr uint64_t kVkVaEncodeHashSeed = 0xcbf29ce484222325ull;
uint64_t VkVaEncodeHash(uint64_t hash, const void* data, size_t size);

// The quantization deltas a picture's buffers ask for, as an encode packet holds them:
//  - each ROI misc parameter (VAEncMiscParameterBufferROI): its regions from the buffer's bytes after the
//    structure, where the core's snapshot of it puts them, never through its pointer; each clipped to the
//    picture, its value a QP delta (H.264, H.265) or quantizer index delta (AV1). Under rate control a
//    region's value must be a delta (roi_value_is_qp_delta): priorities are not offered; the delta is held
//    within the buffer's min_delta_qp and max_delta_qp when they make a range;
//  - a delta QP per block buffer (VAEncDeltaQpPerBlockBufferType): one signed byte per block, row by row over
//    the picture, the block being the one of 16, 32 or 64 pixels whose grid the buffer fills.
// false, with the reason, for a map the device does not take (config.deltaMap), a buffer too short for
// what it names, a priority, or a block buffer that fills no grid of the picture.
bool VkVaReadDeltaMap(const VkVaEncodeInput& input, const VkVaEncodeConfig& config, VkExtent2D picture, enc::EncodeDeltaMap* map,
                      std::string* error);

// The rolling intra refresh a picture's VAEncMiscParameterRIR asks for, in rows of 16-pixel macroblocks
// for every codec (va.h).
struct VkVaIntraRefreshRequest {
    bool rows = false;      // a refresh by rows asked for
    uint32_t location = 0;  // intra_insertion_location: the first row refreshed
    uint32_t size = 0;      // intra_insert_size: the rows refreshed
    int32_t qpDelta = 0;    // qp_delta_for_inserted_intra, signed
};

// The picture's rolling intra refresh; false, with the reason, for columns (rows only are encoded) or a
// refresh of no rows.
bool VkVaReadIntraRefresh(const VkVaEncodeInput& input, VkVaIntraRefreshRequest* request, std::string* error);

// The intra refresh cycle and index of a rolling intra refresh by rows. VAEncMiscParameterRIR counts rows
// of 16-pixel macroblocks for every codec (va.h). The cycle is the picture's rows over intra_insert_size,
// held to the device's longest cycle, to one region per row of the device's largest coding blocks
// (config.intraRefreshRowHeight) and to partitionRows, the rows of the blocks the picture's partitions
// start at. The regions split the picture's rows evenly, and the index is the region
// intra_insertion_location falls in. false, with the reason, when the device offers no intra refresh, the
// location is past the picture, or the cycle has fewer than two regions.
bool VkVaRefreshCycle(const VkVaIntraRefreshRequest& request, const VkVaEncodeConfig& config, uint32_t pictureHeight,
                      uint32_t partitionRows, enc::EncodeIntraRefresh* refresh, std::string* error);

// A coded sequence's temporal layers (VAEncMiscParameterTemporalLayerStructure): the layer count and the
// layers of the pictures after the first in coding order, repeating with the period (va.h: the first
// picture of a coded sequence is in layer 0). One layer when the client sends no structure.
struct VkVaTemporalLayers {
    uint32_t count = 1;
    std::vector<uint32_t> pattern;  // layer_id[0 .. periodicity - 1]

    // The layer of the picture k pictures after the coded sequence's first, in coding order.
    uint32_t LayerOf(uint64_t k) const { return ((k == 0) || pattern.empty()) ? 0 : pattern[(k - 1) % pattern.size()]; }
    // The pattern repeats every 2^(count - 1) pictures and a picture's layer is the number of trailing zero
    // bits of its index, counted down from the top layer (the dyadic pattern of the codec chapters).
    bool Dyadic() const;
    bool operator==(const VkVaTemporalLayers& o) const { return (count == o.count) && (pattern == o.pattern); }
};

// The picture's layer structure, when it sends one (*present; the last one counts); false, with the
// reason, for more layers than maxLayers, a period outside 1 to 32 or a layer past the count.
bool VkVaReadTemporalLayers(const VkVaEncodeInput& input, uint32_t maxLayers, VkVaTemporalLayers* layers, bool* present,
                            std::string* error);

// The partitions (H.264 slices, H.265 slice segments) a translator lays out for a refresh cycle: one per
// region, the refreshed one intra, when the session refreshes per picture partition; 0 when it refreshes
// by rows of blocks, where the implementation lays out the regions and the client's slices stay.
uint32_t VkVaRefreshPartitions(const VkVaEncodeConfig& config, const enc::EncodeIntraRefresh& cycle);

// The misc parameter of type T in a VAEncMiscParameterBuffer, zero beyond what the client sent. The buffer's
// type is read as its 32 bits: a client's value need not be a VAEncMiscParameterType.
static_assert(sizeof(VAEncMiscParameterType) == sizeof(uint32_t), "a misc parameter's type is read as 32 bits");
template <typename T>
bool VkVaMiscAs(const VkVaEncodeBuffer& buffer, VAEncMiscParameterType type, T* out) {
    uint32_t bufferType = 0;
    if ((buffer.data == nullptr) || (buffer.Size() < sizeof(uint32_t))) {
        return false;
    }
    memcpy(&bufferType, buffer.data, sizeof(uint32_t));
    if (bufferType != static_cast<uint32_t>(type)) {
        return false;
    }
    // Zeroed by bytes: an assignment would name every member, deprecated ones included
    // (VAEncMiscParameterBufferMaxFrameSize::type).
    memset(out, 0, sizeof(T));
    memcpy(out, buffer.data + sizeof(uint32_t), std::min(sizeof(T), buffer.Size() - sizeof(uint32_t)));
    return true;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_ENCODE_INPUT_H_
