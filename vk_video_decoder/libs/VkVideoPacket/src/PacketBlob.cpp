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

#include "vkvideo_packet/PacketBlob.h"

#include <cstring>

#include "vkvideo_dpb/vvs_dpb_map.h"
#include "vkvideo_packet/PacketStdCanonical.h"

namespace vk {
namespace video {
namespace packet {

uint32_t Crc32(const uint8_t* data, size_t size, uint32_t crc) {
    crc = ~crc;
    for (size_t i = 0; i < size; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

size_t Blob::Append(const void* source, size_t size, size_t alignment) {
    const size_t at = (m_data.size() + alignment - 1) & ~(alignment - 1);
    m_data.resize(at + size, 0);
    if (size > 0) {
        memcpy(m_data.data() + at, source, size);
    }
    return at;
}

size_t Blob::Reserve(size_t size, size_t alignment) {
    const size_t at = (m_data.size() + alignment - 1) & ~(alignment - 1);
    m_data.resize(at + size, 0);
    return at;
}

void Blob::Resolve() {
    m_resolved.assign((m_data.size() + sizeof(uint64_t) - 1) / sizeof(uint64_t), 0);
    if (m_data.empty()) {
        return;
    }
    uint8_t* base = reinterpret_cast<uint8_t*>(m_resolved.data());
    memcpy(base, m_data.data(), m_data.size());
    for (const Fixup& fixup : m_fixups) {
        const void* target = base + fixup.target;
        memcpy(base + fixup.slot, &target, sizeof(target));
    }
}

uint32_t Blob::Crc() const {
    std::vector<uint8_t> bytes(m_data);
    for (const Fixup& fixup : m_fixups) {
        memset(bytes.data() + fixup.slot, 0, sizeof(void*));
    }
    return Crc32(bytes.data(), bytes.size());
}

namespace {

void PutU64(std::vector<uint8_t>& out, uint64_t value) {
    for (int i = 0; i < 8; i++) {
        out.push_back(static_cast<uint8_t>(value >> (8 * i)));
    }
}

bool GetU64(const uint8_t* data, size_t size, size_t* offset, uint64_t* value) {
    if ((*offset > size) || (size - *offset < 8)) {
        return false;
    }
    *value = 0;
    for (int i = 0; i < 8; i++) {
        *value |= static_cast<uint64_t>(data[*offset + i]) << (8 * i);
    }
    *offset += 8;
    return true;
}

}  // namespace

void Blob::Serialize(std::vector<uint8_t>& out) const {
    PutU64(out, m_data.size());
    PutU64(out, m_fixups.size());
    out.insert(out.end(), m_data.begin(), m_data.end());
    for (const Fixup& fixup : m_fixups) {
        PutU64(out, fixup.slot);
        PutU64(out, fixup.target);
    }
}

bool Blob::Parse(const uint8_t* data, size_t size, size_t* offset) {
    uint64_t dataSize = 0;
    uint64_t fixupCount = 0;
    if (!GetU64(data, size, offset, &dataSize) || !GetU64(data, size, offset, &fixupCount)) {
        return false;
    }
    if ((dataSize > size - *offset) || (fixupCount > (size - *offset - dataSize) / 16)) {
        return false;
    }
    m_data.assign(data + *offset, data + *offset + dataSize);
    *offset += dataSize;
    m_fixups.resize(fixupCount);
    for (Fixup& fixup : m_fixups) {
        GetU64(data, size, offset, &fixup.slot);
        GetU64(data, size, offset, &fixup.target);
        if ((fixup.slot + sizeof(void*) > dataSize) || (fixup.target > dataSize)) {
            return false;
        }
    }
    m_resolved.clear();
    return true;
}

namespace {

// The Std structures' canonical copies, which the overloads below would hide.
using vk::video::packet::Canonicalize;

// Canonical copies of the Vulkan structures a packet holds, as PacketStdCanonical.h makes those of
// the Std structures: member by member into zeroed bytes.
void Canonicalize(const VkVideoDecodeH264PictureInfoKHR& s, VkVideoDecodeH264PictureInfoKHR* c) {
    memset(c, 0, sizeof(*c));
    c->sType = s.sType;
    c->pNext = s.pNext;
    c->pStdPictureInfo = s.pStdPictureInfo;
    c->sliceCount = s.sliceCount;
    c->pSliceOffsets = s.pSliceOffsets;
}
void Canonicalize(const VkVideoDecodeH265PictureInfoKHR& s, VkVideoDecodeH265PictureInfoKHR* c) {
    memset(c, 0, sizeof(*c));
    c->sType = s.sType;
    c->pNext = s.pNext;
    c->pStdPictureInfo = s.pStdPictureInfo;
    c->sliceSegmentCount = s.sliceSegmentCount;
    c->pSliceSegmentOffsets = s.pSliceSegmentOffsets;
}
void Canonicalize(const VkVideoDecodeAV1PictureInfoKHR& s, VkVideoDecodeAV1PictureInfoKHR* c) {
    memset(c, 0, sizeof(*c));
    c->sType = s.sType;
    c->pNext = s.pNext;
    c->pStdPictureInfo = s.pStdPictureInfo;
    memcpy(c->referenceNameSlotIndices, s.referenceNameSlotIndices, sizeof(c->referenceNameSlotIndices));
    c->frameHeaderOffset = s.frameHeaderOffset;
    c->tileCount = s.tileCount;
    c->pTileOffsets = s.pTileOffsets;
    c->pTileSizes = s.pTileSizes;
}
void Canonicalize(const VkVideoDecodeVP9PictureInfoKHR& s, VkVideoDecodeVP9PictureInfoKHR* c) {
    memset(c, 0, sizeof(*c));
    c->sType = s.sType;
    c->pNext = s.pNext;
    c->pStdPictureInfo = s.pStdPictureInfo;
    memcpy(c->referenceNameSlotIndices, s.referenceNameSlotIndices, sizeof(c->referenceNameSlotIndices));
    c->uncompressedHeaderOffset = s.uncompressedHeaderOffset;
    c->compressedHeaderOffset = s.compressedHeaderOffset;
    c->tilesOffset = s.tilesOffset;
}
void Canonicalize(const VkVideoDecodeH264InlineSessionParametersInfoKHR& s, VkVideoDecodeH264InlineSessionParametersInfoKHR* c) {
    memset(c, 0, sizeof(*c));
    c->sType = s.sType;
    c->pNext = s.pNext;
    c->pStdSPS = s.pStdSPS;
    c->pStdPPS = s.pStdPPS;
}
void Canonicalize(const VkVideoDecodeH265InlineSessionParametersInfoKHR& s, VkVideoDecodeH265InlineSessionParametersInfoKHR* c) {
    memset(c, 0, sizeof(*c));
    c->sType = s.sType;
    c->pNext = s.pNext;
    c->pStdVPS = s.pStdVPS;
    c->pStdSPS = s.pStdSPS;
    c->pStdPPS = s.pStdPPS;
}
void Canonicalize(const VkVideoDecodeAV1InlineSessionParametersInfoKHR& s, VkVideoDecodeAV1InlineSessionParametersInfoKHR* c) {
    memset(c, 0, sizeof(*c));
    c->sType = s.sType;
    c->pNext = s.pNext;
    c->pStdSequenceHeader = s.pStdSequenceHeader;
}
void Canonicalize(const VvsDpbMapEntry& s, VvsDpbMapEntry* c) {
    memset(c, 0, sizeof(*c));
    c->surface = s.surface;
    c->flags = s.flags;
    c->frameIdx = s.frameIdx;
    c->picOrderCnt[0] = s.picOrderCnt[0];
    c->picOrderCnt[1] = s.picOrderCnt[1];
    c->pAV1ReferenceInfo = s.pAV1ReferenceInfo;
    c->codedExtent = s.codedExtent;
}

// Appends canonical copies of count elements at source and, unless slot is kNone, records that the
// pointer at slot points at them. Returns their offset, or kNone for a null source with a slot.
template <typename T>
size_t Put(Blob& b, size_t slot, const T* source, size_t count = 1) {
    if (source == nullptr) {
        return Blob::kNone;
    }
    const size_t at = b.Reserve(sizeof(T) * count, alignof(T));
    for (size_t i = 0; i < count; i++) {
        T copy;
        Canonicalize(source[i], &copy);
        memcpy(b.Mutable(at + i * sizeof(T)), &copy, sizeof(T));
    }
    if (slot != Blob::kNone) {
        b.AddFixup(slot, at);
    }
    return at;
}

#define SLOT(at, Type, member) ((at) + offsetof(Type, member))

void CopyH264Sps(Blob& b, size_t at, const StdVideoH264SequenceParameterSet& s) {
    Put(b, SLOT(at, StdVideoH264SequenceParameterSet, pOffsetForRefFrame), s.pOffsetForRefFrame,
        s.num_ref_frames_in_pic_order_cnt_cycle);
    Put(b, SLOT(at, StdVideoH264SequenceParameterSet, pScalingLists), s.pScalingLists);
    const size_t vui = Put(b, SLOT(at, StdVideoH264SequenceParameterSet, pSequenceParameterSetVui), s.pSequenceParameterSetVui);
    if (vui != Blob::kNone) {
        Put(b, SLOT(vui, StdVideoH264SequenceParameterSetVui, pHrdParameters), s.pSequenceParameterSetVui->pHrdParameters);
    }
}

void CopyH264Pps(Blob& b, size_t at, const StdVideoH264PictureParameterSet& s) {
    Put(b, SLOT(at, StdVideoH264PictureParameterSet, pScalingLists), s.pScalingLists);
}

// An H.265 HRD codes its sub-layer parameters for every sub-layer up to the highest (E.2.2).
void CopyH265Hrd(Blob& b, size_t at, const StdVideoH265HrdParameters& hrd, uint32_t subLayers) {
    Put(b, SLOT(at, StdVideoH265HrdParameters, pSubLayerHrdParametersNal), hrd.pSubLayerHrdParametersNal, subLayers);
    Put(b, SLOT(at, StdVideoH265HrdParameters, pSubLayerHrdParametersVcl), hrd.pSubLayerHrdParametersVcl, subLayers);
}

void CopyH265Vps(Blob& b, size_t at, const StdVideoH265VideoParameterSet& s) {
    Put(b, SLOT(at, StdVideoH265VideoParameterSet, pDecPicBufMgr), s.pDecPicBufMgr);
    const size_t hrd = Put(b, SLOT(at, StdVideoH265VideoParameterSet, pHrdParameters), s.pHrdParameters);
    if (hrd != Blob::kNone) {
        CopyH265Hrd(b, hrd, *s.pHrdParameters, s.vps_max_sub_layers_minus1 + 1u);
    }
    Put(b, SLOT(at, StdVideoH265VideoParameterSet, pProfileTierLevel), s.pProfileTierLevel);
}

void CopyH265Sps(Blob& b, size_t at, const StdVideoH265SequenceParameterSet& s) {
    using Sps = StdVideoH265SequenceParameterSet;
    Put(b, SLOT(at, Sps, pProfileTierLevel), s.pProfileTierLevel);
    Put(b, SLOT(at, Sps, pDecPicBufMgr), s.pDecPicBufMgr);
    Put(b, SLOT(at, Sps, pScalingLists), s.pScalingLists);
    Put(b, SLOT(at, Sps, pShortTermRefPicSet), s.pShortTermRefPicSet, s.num_short_term_ref_pic_sets);
    Put(b, SLOT(at, Sps, pLongTermRefPicsSps), s.pLongTermRefPicsSps);
    const size_t vui = Put(b, SLOT(at, Sps, pSequenceParameterSetVui), s.pSequenceParameterSetVui);
    if (vui != Blob::kNone) {
        const StdVideoH265HrdParameters* hrdSource = s.pSequenceParameterSetVui->pHrdParameters;
        const size_t hrd = Put(b, SLOT(vui, StdVideoH265SequenceParameterSetVui, pHrdParameters), hrdSource);
        if (hrd != Blob::kNone) {
            CopyH265Hrd(b, hrd, *hrdSource, s.sps_max_sub_layers_minus1 + 1u);
        }
    }
    Put(b, SLOT(at, Sps, pPredictorPaletteEntries), s.pPredictorPaletteEntries);
}

void CopyH265Pps(Blob& b, size_t at, const StdVideoH265PictureParameterSet& s) {
    Put(b, SLOT(at, StdVideoH265PictureParameterSet, pScalingLists), s.pScalingLists);
    Put(b, SLOT(at, StdVideoH265PictureParameterSet, pPredictorPaletteEntries), s.pPredictorPaletteEntries);
}

void CopyAv1SequenceHeader(Blob& b, size_t at, const StdVideoAV1SequenceHeader& s) {
    Put(b, SLOT(at, StdVideoAV1SequenceHeader, pColorConfig), s.pColorConfig);
    Put(b, SLOT(at, StdVideoAV1SequenceHeader, pTimingInfo), s.pTimingInfo);
}

void CopyAv1PictureInfo(Blob& b, size_t at, const StdVideoDecodeAV1PictureInfo& s) {
    using Info = StdVideoDecodeAV1PictureInfo;
    const size_t tile = Put(b, SLOT(at, Info, pTileInfo), s.pTileInfo);
    if (tile != Blob::kNone) {
        const StdVideoAV1TileInfo& t = *s.pTileInfo;
        Put(b, SLOT(tile, StdVideoAV1TileInfo, pMiColStarts), t.pMiColStarts, t.TileCols);
        Put(b, SLOT(tile, StdVideoAV1TileInfo, pMiRowStarts), t.pMiRowStarts, t.TileRows);
        Put(b, SLOT(tile, StdVideoAV1TileInfo, pWidthInSbsMinus1), t.pWidthInSbsMinus1, t.TileCols);
        Put(b, SLOT(tile, StdVideoAV1TileInfo, pHeightInSbsMinus1), t.pHeightInSbsMinus1, t.TileRows);
    }
    Put(b, SLOT(at, Info, pQuantization), s.pQuantization);
    Put(b, SLOT(at, Info, pSegmentation), s.pSegmentation);
    Put(b, SLOT(at, Info, pLoopFilter), s.pLoopFilter);
    Put(b, SLOT(at, Info, pCDEF), s.pCDEF);
    Put(b, SLOT(at, Info, pLoopRestoration), s.pLoopRestoration);
    Put(b, SLOT(at, Info, pGlobalMotion), s.pGlobalMotion);
    Put(b, SLOT(at, Info, pFilmGrain), s.pFilmGrain);
}

void CopyVp9PictureInfo(Blob& b, size_t at, const StdVideoDecodeVP9PictureInfo& s) {
    using Info = StdVideoDecodeVP9PictureInfo;
    Put(b, SLOT(at, Info, pColorConfig), s.pColorConfig);
    Put(b, SLOT(at, Info, pLoopFilter), s.pLoopFilter);
    Put(b, SLOT(at, Info, pSegmentation), s.pSegmentation);
}

// Copies the structure at source, of a type the codec picture information's chain may hold, and the
// structures it points at, and records the pointer at slot to it. Returns the copy's offset, or
// kNone for a structure of an unknown type.
size_t CopyChainElement(Blob& b, size_t slot, const VkBaseInStructure* source) {
    switch (source->sType) {
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR: {
            const auto& info = *reinterpret_cast<const VkVideoDecodeH264PictureInfoKHR*>(source);
            const size_t at = Put(b, slot, &info);
            Put(b, SLOT(at, VkVideoDecodeH264PictureInfoKHR, pStdPictureInfo), info.pStdPictureInfo);
            Put(b, SLOT(at, VkVideoDecodeH264PictureInfoKHR, pSliceOffsets), info.pSliceOffsets, info.sliceCount);
            return at;
        }
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR: {
            const auto& info = *reinterpret_cast<const VkVideoDecodeH265PictureInfoKHR*>(source);
            const size_t at = Put(b, slot, &info);
            Put(b, SLOT(at, VkVideoDecodeH265PictureInfoKHR, pStdPictureInfo), info.pStdPictureInfo);
            Put(b, SLOT(at, VkVideoDecodeH265PictureInfoKHR, pSliceSegmentOffsets), info.pSliceSegmentOffsets,
                info.sliceSegmentCount);
            return at;
        }
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR: {
            const auto& info = *reinterpret_cast<const VkVideoDecodeAV1PictureInfoKHR*>(source);
            const size_t at = Put(b, slot, &info);
            const size_t std = Put(b, SLOT(at, VkVideoDecodeAV1PictureInfoKHR, pStdPictureInfo), info.pStdPictureInfo);
            if (std != Blob::kNone) {
                CopyAv1PictureInfo(b, std, *info.pStdPictureInfo);
            }
            Put(b, SLOT(at, VkVideoDecodeAV1PictureInfoKHR, pTileOffsets), info.pTileOffsets, info.tileCount);
            Put(b, SLOT(at, VkVideoDecodeAV1PictureInfoKHR, pTileSizes), info.pTileSizes, info.tileCount);
            return at;
        }
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR: {
            const auto& info = *reinterpret_cast<const VkVideoDecodeVP9PictureInfoKHR*>(source);
            const size_t at = Put(b, slot, &info);
            const size_t std = Put(b, SLOT(at, VkVideoDecodeVP9PictureInfoKHR, pStdPictureInfo), info.pStdPictureInfo);
            if (std != Blob::kNone) {
                CopyVp9PictureInfo(b, std, *info.pStdPictureInfo);
            }
            return at;
        }
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_INLINE_SESSION_PARAMETERS_INFO_KHR: {
            const auto& info = *reinterpret_cast<const VkVideoDecodeH264InlineSessionParametersInfoKHR*>(source);
            const size_t at = Put(b, slot, &info);
            const size_t sps = Put(b, SLOT(at, VkVideoDecodeH264InlineSessionParametersInfoKHR, pStdSPS), info.pStdSPS);
            if (sps != Blob::kNone) {
                CopyH264Sps(b, sps, *info.pStdSPS);
            }
            const size_t pps = Put(b, SLOT(at, VkVideoDecodeH264InlineSessionParametersInfoKHR, pStdPPS), info.pStdPPS);
            if (pps != Blob::kNone) {
                CopyH264Pps(b, pps, *info.pStdPPS);
            }
            return at;
        }
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_INLINE_SESSION_PARAMETERS_INFO_KHR: {
            const auto& info = *reinterpret_cast<const VkVideoDecodeH265InlineSessionParametersInfoKHR*>(source);
            const size_t at = Put(b, slot, &info);
            const size_t vps = Put(b, SLOT(at, VkVideoDecodeH265InlineSessionParametersInfoKHR, pStdVPS), info.pStdVPS);
            if (vps != Blob::kNone) {
                CopyH265Vps(b, vps, *info.pStdVPS);
            }
            const size_t sps = Put(b, SLOT(at, VkVideoDecodeH265InlineSessionParametersInfoKHR, pStdSPS), info.pStdSPS);
            if (sps != Blob::kNone) {
                CopyH265Sps(b, sps, *info.pStdSPS);
            }
            const size_t pps = Put(b, SLOT(at, VkVideoDecodeH265InlineSessionParametersInfoKHR, pStdPPS), info.pStdPPS);
            if (pps != Blob::kNone) {
                CopyH265Pps(b, pps, *info.pStdPPS);
            }
            return at;
        }
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_INLINE_SESSION_PARAMETERS_INFO_KHR: {
            const auto& info = *reinterpret_cast<const VkVideoDecodeAV1InlineSessionParametersInfoKHR*>(source);
            const size_t at = Put(b, slot, &info);
            const size_t seq =
                Put(b, SLOT(at, VkVideoDecodeAV1InlineSessionParametersInfoKHR, pStdSequenceHeader), info.pStdSequenceHeader);
            if (seq != Blob::kNone) {
                CopyAv1SequenceHeader(b, seq, *info.pStdSequenceHeader);
            }
            return at;
        }
        default:
            return Blob::kNone;
    }
}

}  // namespace

VkVideoCodecOperationFlagBitsKHR CodecOperationOf(const void* pCodecPictureInfo) {
    const auto* info = static_cast<const VkBaseInStructure*>(pCodecPictureInfo);
    if (info == nullptr) {
        return VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    }
    switch (info->sType) {
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR:
            return VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR:
            return VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR:
            return VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR:
            return VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
        default:
            return VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    }
}

bool CopyCodecPictureInfo(const void* pCodecPictureInfo, Blob& blob, std::string& error) {
    const auto* element = static_cast<const VkBaseInStructure*>(pCodecPictureInfo);
    if (CodecOperationOf(element) == VK_VIDEO_CODEC_OPERATION_NONE_KHR) {
        error = "the codec picture information is not a decode picture information structure";
        return false;
    }
    size_t at = CopyChainElement(blob, Blob::kNone, element);
    for (element = element->pNext; element != nullptr; element = element->pNext) {
        at = CopyChainElement(blob, at + offsetof(VkBaseInStructure, pNext), element);
        if (at == Blob::kNone) {
            error = "the codec picture information chains a structure of type " + std::to_string(element->sType);
            return false;
        }
    }
    return true;
}

bool CopySetupReferenceInfo(VkVideoCodecOperationFlagBitsKHR codec, const void* pStdReferenceInfo, Blob& blob) {
    if (pStdReferenceInfo == nullptr) {
        return true;
    }
    switch (codec) {
        case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
            Put(blob, Blob::kNone, static_cast<const StdVideoDecodeH264ReferenceInfo*>(pStdReferenceInfo));
            return true;
        case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
            Put(blob, Blob::kNone, static_cast<const StdVideoDecodeH265ReferenceInfo*>(pStdReferenceInfo));
            return true;
        case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
            Put(blob, Blob::kNone, static_cast<const StdVideoDecodeAV1ReferenceInfo*>(pStdReferenceInfo));
            return true;
        default:
            return false;
    }
}

bool CopyReferenceEntries(const void* pEntries, uint32_t count, Blob& blob) {
    if (count == 0) {
        return true;
    }
    if ((pEntries == nullptr) || (count > VVS_DPB_MAP_MAX_ENTRIES)) {
        return false;
    }
    const auto* entries = static_cast<const VvsDpbMapEntry*>(pEntries);
    const size_t at = Put(blob, Blob::kNone, entries, count);
    for (uint32_t i = 0; i < count; i++) {
        Put(blob, at + i * sizeof(VvsDpbMapEntry) + offsetof(VvsDpbMapEntry, pAV1ReferenceInfo), entries[i].pAV1ReferenceInfo);
    }
    return true;
}

bool CopyParameterSet(ParameterSetKind kind, const void* pStd, Blob& blob) {
    if (pStd == nullptr) {
        return false;
    }
    switch (kind) {
        case ParameterSetKind::H264Sps: {
            const auto& s = *static_cast<const StdVideoH264SequenceParameterSet*>(pStd);
            CopyH264Sps(blob, Put(blob, Blob::kNone, &s), s);
            return true;
        }
        case ParameterSetKind::H264Pps: {
            const auto& s = *static_cast<const StdVideoH264PictureParameterSet*>(pStd);
            CopyH264Pps(blob, Put(blob, Blob::kNone, &s), s);
            return true;
        }
        case ParameterSetKind::H265Vps: {
            const auto& s = *static_cast<const StdVideoH265VideoParameterSet*>(pStd);
            CopyH265Vps(blob, Put(blob, Blob::kNone, &s), s);
            return true;
        }
        case ParameterSetKind::H265Sps: {
            const auto& s = *static_cast<const StdVideoH265SequenceParameterSet*>(pStd);
            CopyH265Sps(blob, Put(blob, Blob::kNone, &s), s);
            return true;
        }
        case ParameterSetKind::H265Pps: {
            const auto& s = *static_cast<const StdVideoH265PictureParameterSet*>(pStd);
            CopyH265Pps(blob, Put(blob, Blob::kNone, &s), s);
            return true;
        }
        case ParameterSetKind::Av1SequenceHeader: {
            const auto& s = *static_cast<const StdVideoAV1SequenceHeader*>(pStd);
            CopyAv1SequenceHeader(blob, Put(blob, Blob::kNone, &s), s);
            return true;
        }
    }
    return false;
}

}  // namespace packet
}  // namespace video
}  // namespace vk
