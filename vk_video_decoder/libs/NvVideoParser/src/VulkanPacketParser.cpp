/*
 * Copyright 2021 NVIDIA Corporation.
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
 * VulkanPacketParser.cpp: the packet parser (VkVideoPacketParser.h). It is the codec parser's
 * client: it turns the picture data, sequences, parameter sets and display events the parser
 * reports into the items the player takes, and builds each picture's decode packet from the parsed
 * syntax.
 */

#include <assert.h>
#include <stdint.h>
#include <string.h>

#include <algorithm>

#include "vkvideo_parser/VkVideoPacketParser.h"
#include "NvVideoParser/nvVulkanVideoUtils.h"
#include "vkvideo_parser/PictureBufferBase.h"
#include "vkvideo_parser/StdVideoPictureParametersSet.h"
#include "VulkanVideoDecoder.h"

#undef min
#undef max

static const uint32_t topFieldShift = 0;
static const uint32_t topFieldMask = (1 << topFieldShift);
static const uint32_t bottomFieldShift = 1;
static const uint32_t bottomFieldMask = (1 << bottomFieldShift);
static const uint32_t fieldIsReferenceMask = (topFieldMask | bottomFieldMask);

static const uint32_t MAX_DPB_REF_SLOTS = 16;
static const uint32_t MAX_DPB_REF_AND_SETUP_SLOTS = MAX_DPB_REF_SLOTS + 1;  // plus 1 for the current picture (h.264 only)

// The packet parser's working state for one picture: what it gathers from the parser's picture data
// and turns into the decode packet it hands the player.
struct VkParserPerFrameDecodeParameters {
    int currPicIdx; /** Output index of the current picture                       */

    // VPS
    const StdVideoPictureParametersSet* pStdVps;
    // SPS
    const StdVideoPictureParametersSet* pStdSps;
    // PPS
    const StdVideoPictureParametersSet* pStdPps;

    // Bitstream data
    uint32_t firstSliceIndex;
    uint32_t numSlices;
    size_t bitstreamDataOffset;                            // bitstream data offset in bitstreamData buffer
    size_t bitstreamDataLen;                               // Number of bytes in bitstream data buffer
    VkSharedBaseObj<VulkanBitstreamBuffer> bitstreamData;  // bitstream data for this picture (slice-layer)
    VkVideoDecodeInfoKHR decodeFrameInfo;
    uint32_t useInlinedPictureParameters : 1;  // maintenance2 inline params on VkVideoDecode*PictureInfoKHR::pNext
};

namespace NvVulkanDecoder {

// The storage of a picture's Vulkan and Std structures, one per codec. Each is plain data, zeroed
// whole before a picture fills it.

/******************************************************/
//! \struct nvVideoH264PicParameters
//! H.264 picture parameters
/******************************************************/
struct nvVideoH264PicParameters {
    StdVideoDecodeH264PictureInfo stdPictureInfo;
    VkVideoDecodeH264PictureInfoKHR pictureInfo;
    VkVideoDecodeH264InlineSessionParametersInfoKHR inlineSessionParameters;
    StdVideoDecodeH264ReferenceInfo setupReferenceInfo;
};

/*******************************************************/
//! \struct nvVideoH265PicParameters
//! HEVC picture parameters
/*******************************************************/
struct nvVideoH265PicParameters {
    StdVideoDecodeH265PictureInfo stdPictureInfo;
    VkVideoDecodeH265PictureInfoKHR pictureInfo;
    VkVideoDecodeH265InlineSessionParametersInfoKHR inlineSessionParameters;
    StdVideoDecodeH265ReferenceInfo setupReferenceInfo;
};

struct nvVideoAV1PicParameters {
    // Maximum number of tiles specified by any defined level
    uint32_t tileOffsets[256];
    uint32_t tileSizes[256];
    uint16_t MiColStarts[64];
    uint16_t MiRowStarts[64];
    uint16_t width_in_sbs_minus_1[64];
    uint16_t height_in_sbs_minus_1[64];
    StdVideoDecodeAV1PictureInfo stdPictureInfo;  // memory for the pointer in pictureInfo
    VkVideoDecodeAV1PictureInfoKHR pictureInfo;
    VkVideoDecodeAV1InlineSessionParametersInfoKHR inlineSessionParameters;
};

struct nvVideoVP9PicParameters {
    StdVideoDecodeVP9PictureInfo stdPictureInfo;
    StdVideoVP9ColorConfig stdColorConfig;
    StdVideoVP9Segmentation stdSegment;
    StdVideoVP9LoopFilter stdLoopFilter;
    VkVideoDecodeVP9PictureInfoKHR vkPictureInfo;
};

static vkPicBuffBase* GetPic(VkPicIf* pPicBuf) { return (vkPicBuffBase*)pPicBuf; }

class VulkanPacketParser : public VkParserVideoDecodeClient, public vk::video::dec::IPacketParser {
   public:
    enum { MAX_FRM_CNT = 32 };
    enum { HEVC_MAX_DPB_SLOTS = 16 };

    VulkanPacketParser(const vk::video::dec::PacketParserCreateInfo& createInfo);
    virtual ~VulkanPacketParser() { Deinitialize(); }

    VkResult Initialize(const vk::video::dec::PacketParserCreateInfo& createInfo);

    // IPacketParser
    VkResult Parse(const VkParserSourceDataPacket* pPacket, size_t* pParsedBytes, bool doPartialParsing) override;
    uint64_t GetRefusedUnitCount() const override { return m_vkParser ? m_vkParser->GetRefusedUnitCount() : 0; }
    uint64_t GetUnsupportedPictureCount() const override { return m_vkParser ? m_vkParser->GetUnsupportedPictureCount() : 0; }

    // VkParserVideoDecodeClient: the codec parser's calls.
    int32_t BeginSequence(const VkParserSequenceInfo* pnvsi) override;
    bool AllocPictureBuffer(VkPicIf** ppPicBuf) override;
    bool DecodePicture(VkParserPictureData* pParserPictureData) override;
    bool UpdatePictureParameters(VkSharedBaseObj<StdVideoPictureParametersSet>& pictureParametersObject,
                                 VkSharedBaseObj<VkVideoRefCountBase>& client) override;
    bool DisplayPicture(VkPicIf* pPicBuf, int64_t llPTS) override;
    void UnhandledNALU(const uint8_t* /*pbData*/, size_t /*cbData*/) override {}
    VkDeviceSize GetBitstreamBuffer(VkDeviceSize size, VkDeviceSize minBitstreamBufferOffsetAlignment,
                                    VkDeviceSize minBitstreamBufferSizeAlignment, const uint8_t* pInitializeBufferMemory,
                                    VkDeviceSize initializeBufferMemorySize,
                                    VkSharedBaseObj<VulkanBitstreamBuffer>& bitstreamBuffer) override;

   private:
    void Deinitialize();

    bool DecodePicture(VkParserPictureData* pParserPictureData, vkPicBuffBase* pVkPicBuff,
                       VkParserDecodePictureInfo* pDecodePictureInfo);

    int8_t GetPicIdx(vkPicBuffBase*);
    int8_t GetPicIdx(VkPicIf* pPicBuf);

    void FillReferenceStateH264(const VkParserH264PictureData* pin, vk::video::dec::DecodePacket& packet);
    void FillReferenceStateH265(const VkParserHevcPictureData* pin, vk::video::dec::DecodePacket& packet);
    void FillReferenceStateAV1(const VkParserAv1PictureData* pin, vk::video::dec::DecodePacket& packet);
    void FillReferenceStateVP9(const VkParserVp9PictureData* pin, vk::video::dec::DecodePacket& packet);

    // Keeps a reference on each picture while the decode context holds it in a DPB slot, so the
    // player's pool does not give the picture out again before its slot is released.
    void HoldSlotPictures(const vk::video::dec::SubmitResult& submitResult, vkPicBuffBase* pTarget);
    void ReleaseSlotPictures();

    VkSharedBaseObj<VulkanVideoDecodeParser> m_vkParser;
    vk::video::dec::IParserItemHandler* m_pHandler;
    VkVideoCodecOperationFlagBitsKHR m_codecType;
    uint32_t m_maxNumDecodeSurfaces;
    bool m_inlineSessionParameters;
    // The last sequence the player accepted, which its decode context is configured for.
    VkParserSequenceInfo m_nvsi;
    // The pictures DPB slots hold, by picture index.
    vkPicBuffBase* m_slotPictures[MAX_FRM_CNT];
};

bool VulkanPacketParser::DecodePicture(VkParserPictureData* pd) {
    if (!pd->pCurrPic) {
        return false;
    }

    vkPicBuffBase* pVkPicBuff = GetPic(pd->pCurrPic);
    const int32_t picIdx = pVkPicBuff ? pVkPicBuff->m_picIdx : -1;
    if (picIdx >= VulkanPacketParser::MAX_FRM_CNT) {
        assert(0);
        return false;
    }

    VkParserDecodePictureInfo decodePictureInfo = VkParserDecodePictureInfo();

    decodePictureInfo.pictureIndex = picIdx;
    decodePictureInfo.flags.progressiveFrame = pd->progressive_frame;
    decodePictureInfo.flags.fieldPic = pd->field_pic_flag;              // 0 = frame picture, 1 = field picture
    decodePictureInfo.flags.repeatFirstField = pd->repeat_first_field;  // For 3:2 pulldown (number of additional fields,
                                                                        // 2 = frame doubling, 4 = frame tripling)
    decodePictureInfo.flags.refPic = pd->ref_pic_flag;                  // Frame is a reference frame

    // Mark the first field as unpaired Detect unpaired fields
    if (pd->field_pic_flag) {
        decodePictureInfo.flags.bottomField = pd->bottom_field_flag;  // 0 = top field, 1 = bottom field (ignored if
                                                                      // field_pic_flag=0)
        decodePictureInfo.flags.secondField = pd->second_field;       // Second field of a complementary field pair
        decodePictureInfo.flags.topFieldFirst = pd->top_field_first;  // Frame pictures only

        if (!pd->second_field) {
            decodePictureInfo.flags.unpairedField = true;  // Incomplete (half) frame.
        } else {
            if (decodePictureInfo.flags.unpairedField) {
                decodePictureInfo.flags.syncToFirstField = true;
                decodePictureInfo.flags.unpairedField = false;
            }
        }
    }

    decodePictureInfo.frameSyncinfo.unpairedField = decodePictureInfo.flags.unpairedField;
    decodePictureInfo.frameSyncinfo.syncToFirstField = decodePictureInfo.flags.syncToFirstField;

    return DecodePicture(pd, pVkPicBuff, &decodePictureInfo);
}

bool VulkanPacketParser::DisplayPicture(VkPicIf* pPicBuff, int64_t timestamp) {
    vkPicBuffBase* pVkPicBuff = GetPic(pPicBuff);
    assert(pVkPicBuff);

    const int32_t picIdx = pVkPicBuff ? pVkPicBuff->m_picIdx : -1;
    assert(picIdx != -1);
    if (picIdx == -1) {
        return false;
    }

    vk::video::dec::ParserItem item;
    item.type = vk::video::dec::ParserItemType::Output;
    item.surface = static_cast<vk::video::dec::SurfaceId>(picIdx);
    item.timestamp = (VkVideotimestamp)timestamp;
    vk::video::dec::ParserItemResult itemResult;
    const bool result = (m_pHandler->HandleItem(item, &itemResult) == VK_SUCCESS);
    assert(result && "The player could not take the picture for display");
    return result;
}

bool VulkanPacketParser::AllocPictureBuffer(VkPicIf** ppPicBuff) {
    *ppPicBuff = m_pHandler->AcquirePicture();
    return (*ppPicBuff != nullptr);
}

VkDeviceSize VulkanPacketParser::GetBitstreamBuffer(VkDeviceSize size, VkDeviceSize minBitstreamBufferOffsetAlignment,
                                                    VkDeviceSize minBitstreamBufferSizeAlignment,
                                                    const uint8_t* pInitializeBufferMemory, VkDeviceSize initializeBufferMemorySize,
                                                    VkSharedBaseObj<VulkanBitstreamBuffer>& bitstreamBuffer) {
    return m_pHandler->AcquireBitstreamBuffer(size, minBitstreamBufferOffsetAlignment, minBitstreamBufferSizeAlignment,
                                              pInitializeBufferMemory, initializeBufferMemorySize, bitstreamBuffer);
}

VulkanPacketParser::VulkanPacketParser(const vk::video::dec::PacketParserCreateInfo& createInfo)
    : m_vkParser(),
      m_pHandler(createInfo.pHandler),
      m_codecType(createInfo.codec),
      m_maxNumDecodeSurfaces(1),
      m_inlineSessionParameters(createInfo.inlineSessionParameters),
      m_slotPictures() {
    memset(&m_nvsi, 0, sizeof(m_nvsi));
}

VkResult VulkanPacketParser::Initialize(const vk::video::dec::PacketParserCreateInfo& createInfo) {
    VkParserInitDecodeParameters nvdp;

    memset(&nvdp, 0, sizeof(nvdp));
    nvdp.interfaceVersion = NV_VULKAN_VIDEO_PARSER_API_VERSION;
    nvdp.pClient = this;

    nvdp.defaultMinBufferSize = createInfo.defaultMinBufferSize;
    nvdp.bufferOffsetAlignment = createInfo.bufferOffsetAlignment;
    nvdp.bufferSizeAlignment = createInfo.bufferSizeAlignment;

    nvdp.referenceClockRate = createInfo.clockRate;
    nvdp.errorThreshold = createInfo.errorThreshold;
    nvdp.inlineSessionParameters = m_inlineSessionParameters;

    // The parser is created with log level 0, at which it reports its errors only.
    return CreateVulkanVideoDecodeParser(m_codecType, createInfo.pStdExtensionVersion, createInfo.pLogFunc, 0, &nvdp, m_vkParser);
}

void VulkanPacketParser::Deinitialize() {
    ReleaseSlotPictures();
    m_vkParser = nullptr;
}

VkResult VulkanPacketParser::Parse(const VkParserSourceDataPacket* pPacket, size_t* pParsedBytes, bool doPartialParsing) {
    VkParserBitstreamPacket pkt;
    VkResult result;

    memset(&pkt, 0, sizeof(pkt));
    if (pPacket->flags & VK_PARSER_PKT_DISCONTINUITY) {
        // Handle discontinuity separately, in order to flush before any new
        // content
        pkt.bDiscontinuity = true;
        m_vkParser->ParseByteStream(&pkt);  // Send a NULL discontinuity packet
    }
    pkt.pByteStream = pPacket->payload;
    pkt.nDataLength = pPacket->payload_size;
    pkt.bEOS = !!(pPacket->flags & VK_PARSER_PKT_ENDOFSTREAM);
    pkt.bEOP = !!(pPacket->flags & VK_PARSER_PKT_ENDOFPICTURE);
    pkt.bPTSValid = !!(pPacket->flags & VK_PARSER_PKT_TIMESTAMP);
    pkt.llPTS = pPacket->timestamp;
    pkt.bPartialParsing = doPartialParsing;
    if (m_vkParser->ParseByteStream(&pkt, pParsedBytes)) {
        result = VK_SUCCESS;
    } else {
        result = VK_ERROR_INITIALIZATION_FAILED;
    }

    return result;
}

// The surface a picture of the player's pool is: its index in the pool.
int8_t VulkanPacketParser::GetPicIdx(vkPicBuffBase* pPicBuf) {
    if (pPicBuf) {
        int32_t picIndex = pPicBuf->m_picIdx;
        if ((picIndex >= 0) && ((uint32_t)picIndex < m_maxNumDecodeSurfaces)) {
            return (int8_t)picIndex;
        }
    }
    return -1;
}

int8_t VulkanPacketParser::GetPicIdx(VkPicIf* pPicBuf) { return GetPicIdx(GetPic(pPicBuf)); }

static VkVideoComponentBitDepthFlagsKHR BitDepthFlag(uint32_t bitDepthMinus8) {
    switch (bitDepthMinus8) {
        case 0:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
        case 2:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
        case 4:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR;
        default:
            // A depth Vulkan Video has no flag for (9 or 11 bits): the decoder refuses the sequence.
            return VK_VIDEO_COMPONENT_BIT_DEPTH_INVALID_KHR;
    }
}

int32_t VulkanPacketParser::BeginSequence(const VkParserSequenceInfo* pnvsi) {
    // m_nvsi is the last sequence the player accepted, which its decode context is configured for.
    // A sequence the player refuses leaves it as it is.
    bool sequenceUpdate = ((m_nvsi.nMaxWidth != 0) && (m_nvsi.nMaxHeight != 0)) ? true : false;

    uint32_t maxDpbSlots =
        (pnvsi->eCodec == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) ? MAX_DPB_REF_AND_SETUP_SLOTS : MAX_DPB_REF_SLOTS;

    // An AV1 or VP9 sequence whose format is the accepted one's, and whose pictures fit its
    // session, needs nothing new from the decode context. Any other change goes to the player,
    // which may refuse it: a monochrome sequence after a 4:2:0 one of the same size is a new profile.
    const bool sameFormat = sequenceUpdate && (pnvsi->eCodec == m_nvsi.eCodec) && (pnvsi->nChromaFormat == m_nvsi.nChromaFormat) &&
                            (pnvsi->uBitDepthLumaMinus8 == m_nvsi.uBitDepthLumaMinus8) &&
                            (pnvsi->uBitDepthChromaMinus8 == m_nvsi.uBitDepthChromaMinus8) &&
                            (pnvsi->bProgSeq == m_nvsi.bProgSeq) && (pnvsi->codecProfile == m_nvsi.codecProfile) &&
                            (pnvsi->hasFilmGrain == m_nvsi.hasFilmGrain);
    if (pnvsi->eCodec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
        maxDpbSlots = 9;
        // The decoder allocates an AV1 sequence's pictures at its largest frame size (nMaxWidth,
        // nMaxHeight), or at its first frame's when the device decodes no picture that large.
        if (sameFormat && (pnvsi->nCodedWidth <= m_nvsi.nCodedWidth) && (pnvsi->nCodedHeight <= m_nvsi.nCodedHeight) &&
            (pnvsi->nMaxWidth <= m_nvsi.nMaxWidth) && (pnvsi->nMaxHeight <= m_nvsi.nMaxHeight)) {
            return 1;
        }
    } else if (pnvsi->eCodec == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) {
        maxDpbSlots = 9;
        if (sameFormat && (pnvsi->nMaxWidth <= m_nvsi.nMaxWidth) && (pnvsi->nMaxHeight <= m_nvsi.nMaxHeight)) {
            return 1;
        }
    }

    uint32_t configDpbSlots = (pnvsi->nMinNumDpbSlots > 0) ? pnvsi->nMinNumDpbSlots : maxDpbSlots;
    configDpbSlots = std::min<uint32_t>(configDpbSlots, maxDpbSlots);

    vk::video::dec::DecodeFormat format;
    format.codec = pnvsi->eCodec;
    format.codecProfile = pnvsi->codecProfile;
    // A monochrome sequence (H.264 and H.265 chroma_format_idc 0, AV1 mono_chrome) asks for a
    // monochrome profile; the device's capabilities decide whether it decodes it. The four
    // chroma_format_idc values are the same in every codec's Std header.
    switch (pnvsi->nChromaFormat) {
        case STD_VIDEO_H264_CHROMA_FORMAT_IDC_MONOCHROME:
            format.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_MONOCHROME_BIT_KHR;
            break;
        case STD_VIDEO_H264_CHROMA_FORMAT_IDC_420:
            format.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
            break;
        case STD_VIDEO_H264_CHROMA_FORMAT_IDC_422:
            format.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR;
            break;
        case STD_VIDEO_H264_CHROMA_FORMAT_IDC_444:
            format.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
            break;
        default:
            assert(!"Invalid chroma sub-sampling format");
            format.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_INVALID_KHR;
            break;
    }
    format.lumaBitDepth = BitDepthFlag(pnvsi->uBitDepthLumaMinus8);
    format.chromaBitDepth = BitDepthFlag(pnvsi->uBitDepthChromaMinus8);
    format.lumaBitDepthMinus8 = static_cast<uint8_t>(pnvsi->uBitDepthLumaMinus8);
    format.chromaBitDepthMinus8 = static_cast<uint8_t>(pnvsi->uBitDepthChromaMinus8);
    format.interlaced = (pnvsi->canUseFields != 0);
    format.filmGrain = (pnvsi->hasFilmGrain != 0);
    format.codedExtent = {static_cast<uint32_t>(pnvsi->nCodedWidth), static_cast<uint32_t>(pnvsi->nCodedHeight)};
    format.displayArea.offset = {pnvsi->nDisplayOffsetX, pnvsi->nDisplayOffsetY};
    format.displayArea.extent = {static_cast<uint32_t>(pnvsi->nDisplayWidth), static_cast<uint32_t>(pnvsi->nDisplayHeight)};
    // An AV1 frame's size changes inside its sequence, up to the largest the sequence header
    // states (max_frame_width_minus_1, max_frame_height_minus_1).
    if (pnvsi->eCodec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
        format.maxCodedExtent = {static_cast<uint32_t>(pnvsi->nMaxWidth), static_cast<uint32_t>(pnvsi->nMaxHeight)};
    }
    format.minPictureCount = pnvsi->nMinNumDecodeSurfaces;
    format.dpbSlotCount = configDpbSlots;
    format.progressive = (pnvsi->bProgSeq != 0);
    format.frameRateNumerator = NV_FRAME_RATE_NUM(pnvsi->frameRate);
    format.frameRateDenominator = NV_FRAME_RATE_DEN(pnvsi->frameRate);
    format.videoFormat = static_cast<uint8_t>(pnvsi->lVideoFormat);
    format.videoFullRange = (pnvsi->uVideoFullRange != 0);
    format.colorPrimaries = static_cast<uint8_t>(pnvsi->lColorPrimaries);
    format.transferCharacteristics = static_cast<uint8_t>(pnvsi->lTransferCharacteristics);
    format.matrixCoefficients = static_cast<uint8_t>(pnvsi->lMatrixCoefficients);
    format.sequenceUpdate = sequenceUpdate;

    vk::video::dec::ParserItem item;
    item.type = vk::video::dec::ParserItemType::Sequence;
    item.pFormat = &format;
    vk::video::dec::ParserItemResult itemResult;
    if ((m_pHandler->HandleItem(item, &itemResult) != VK_SUCCESS) || (itemResult.configure.pictureCount == 0)) {
        return 0;
    }
    m_nvsi = *pnvsi;
    m_maxNumDecodeSurfaces = pnvsi->nMinNumDecodeSurfaces;
    // The player keeps at least the sequence's minimum number of pictures; any more it keeps are
    // pictures the parser may name too.
    if (itemResult.configure.pictureCount > 1) {
        m_maxNumDecodeSurfaces = itemResult.configure.pictureCount;
    }

    // A new sequence, not an update of the current one, starts with every DPB slot free.
    if (!sequenceUpdate) {
        ReleaseSlotPictures();
    }

    return m_maxNumDecodeSurfaces;
}

bool VulkanPacketParser::UpdatePictureParameters(VkSharedBaseObj<StdVideoPictureParametersSet>& pictureParametersObject,
                                                 VkSharedBaseObj<VkVideoRefCountBase>& client) {
    if (!pictureParametersObject) {
        return false;
    }

    vk::video::dec::ParserItem item;
    item.type = vk::video::dec::ParserItemType::ParameterSet;
    item.pParameterSet = &pictureParametersObject;
    item.pParameterSetClient = &client;
    vk::video::dec::ParserItemResult itemResult;
    return (m_pHandler->HandleItem(item, &itemResult) == VK_SUCCESS);
}

void VulkanPacketParser::HoldSlotPictures(const vk::video::dec::SubmitResult& submitResult, vkPicBuffBase* pTarget) {
    for (uint32_t i = 0; i < submitResult.releasedSurfaceCount; i++) {
        const uint32_t picIdx = submitResult.releasedSurfaces[i];
        if ((picIdx < MAX_FRM_CNT) && (m_slotPictures[picIdx] != nullptr)) {
            m_slotPictures[picIdx]->Release();
            m_slotPictures[picIdx] = nullptr;
        }
    }
    if (submitResult.targetInSlot && (pTarget != nullptr)) {
        const int8_t picIdx = GetPicIdx(pTarget);
        if ((picIdx >= 0) && (m_slotPictures[picIdx] == nullptr)) {
            pTarget->AddRef();
            m_slotPictures[picIdx] = pTarget;
        }
    }
}

void VulkanPacketParser::ReleaseSlotPictures() {
    for (uint32_t picIdx = 0; picIdx < MAX_FRM_CNT; picIdx++) {
        if (m_slotPictures[picIdx] != nullptr) {
            m_slotPictures[picIdx]->Release();
            m_slotPictures[picIdx] = nullptr;
        }
    }
}

// The H.264 reference state: every frame or field pair the parser's DPB marks as a reference, in its
// order. A frame the decoding process infers for a gap in frame_num has no picture.
void VulkanPacketParser::FillReferenceStateH264(const VkParserH264PictureData* pin, vk::video::dec::DecodePacket& packet) {
    packet.referenceCount = 0;
    for (uint32_t inIdx = 0; inIdx < ARRAYSIZE(pin->dpb); inIdx++) {
        const VkParserH264DpbEntry& in = pin->dpb[inIdx];
        // used_for_reference: 1 the top field, 2 the bottom field, 3 both.
        const uint32_t usedForReference = in.used_for_reference & fieldIsReferenceMask;
        if (usedForReference == 0) {
            continue;
        }
        if (packet.referenceCount >= vk::video::dec::MaxReferenceEntries) {
            assert(!"More H.264 references than a DPB holds");
            break;
        }
        const int8_t picIdx = (!in.not_existing && in.pPicBuf) ? GetPicIdx(in.pPicBuf) : -1;
        vk::video::dec::PacketReference& entry = packet.references[packet.referenceCount++];
        entry = vk::video::dec::PacketReference();
        entry.surface = (picIdx >= 0) ? static_cast<uint32_t>(picIdx) : vk::video::dec::NoSurface;
        if (picIdx < 0) {
            entry.flags |= VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT;
        }
        if (in.is_long_term) {
            entry.flags |= VVS_DPB_MAP_ENTRY_LONG_TERM_BIT;
        }
        if (usedForReference != fieldIsReferenceMask) {
            if (usedForReference & topFieldMask) {
                entry.flags |= VVS_DPB_MAP_ENTRY_TOP_FIELD_BIT;
            }
            if (usedForReference & bottomFieldMask) {
                entry.flags |= VVS_DPB_MAP_ENTRY_BOTTOM_FIELD_BIT;
            }
        }
        entry.frameIdx = static_cast<uint16_t>(in.FrameIdx);
        entry.picOrderCnt[0] = in.FieldOrderCnt[0];
        entry.picOrderCnt[1] = in.FieldOrderCnt[1];
    }
}

// The H.265 reference state: the pictures of the parser's RefPics, in its order, and the RefPicSet
// lists as indices into it. Each list keeps its positions, which the slices' ref_idx values index: an
// entry with no picture, a "no reference picture" (H.265 8.3.2), is no entry in its place, and so is
// the rest of the list.
void VulkanPacketParser::FillReferenceStateH265(const VkParserHevcPictureData* pin, vk::video::dec::DecodePacket& packet) {
    uint8_t entryOfRefPic[HEVC_MAX_DPB_SLOTS];
    memset(entryOfRefPic, VVS_DPB_MAP_NO_ENTRY, sizeof(entryOfRefPic));
    packet.referenceCount = 0;
    for (int32_t inIdx = 0; inIdx < HEVC_MAX_DPB_SLOTS; inIdx++) {
        const int8_t picIdx = GetPicIdx(pin->RefPics[inIdx]);
        if (picIdx < 0) {
            continue;
        }
        vk::video::dec::PacketReference& entry = packet.references[packet.referenceCount];
        entry = vk::video::dec::PacketReference();
        entry.surface = static_cast<uint32_t>(picIdx);
        if (pin->IsLongTerm[inIdx] == 1) {
            entry.flags |= VVS_DPB_MAP_ENTRY_LONG_TERM_BIT;
        }
        entry.picOrderCnt[0] = pin->PicOrderCntVal[inIdx];
        entryOfRefPic[inIdx] = static_cast<uint8_t>(packet.referenceCount++);
    }

    auto fillRefPicSetList = [&](const char* name, const int8_t* in, int32_t count, uint8_t* out, size_t outSize) {
        if ((size_t)count > outSize) {
            nvParserErrorLog("FillReferenceStateH265() %s count (%d) must not exceed %zd\n", name, count, outSize);
        }
        const int32_t listed = std::min<int32_t>(count, (int32_t)outSize);
        for (int32_t i = 0; i < (int32_t)outSize; i++) {
            const int8_t idx = (i < listed) ? in[i] : -1;
            out[i] = ((idx >= 0) && (idx < HEVC_MAX_DPB_SLOTS)) ? entryOfRefPic[idx] : VVS_DPB_MAP_NO_ENTRY;
        }
    };
    fillRefPicSetList("RefPicSetStCurrBefore", pin->RefPicSetStCurrBefore, pin->NumPocStCurrBefore, packet.names.h265StCurrBefore,
                      ARRAYSIZE(packet.names.h265StCurrBefore));
    fillRefPicSetList("RefPicSetStCurrAfter", pin->RefPicSetStCurrAfter, pin->NumPocStCurrAfter, packet.names.h265StCurrAfter,
                      ARRAYSIZE(packet.names.h265StCurrAfter));
    fillRefPicSetList("RefPicSetLtCurr", pin->RefPicSetLtCurr, pin->NumPocLtCurr, packet.names.h265LtCurr,
                      ARRAYSIZE(packet.names.h265LtCurr));
}

// The AV1 reference state: the pictures of the eight reference frames, each with the reference
// information the parser saved for its buffer, and the seven names. Every buffer's picture stays a
// reference, a key frame's included: a key frame names no reference, but a hidden one may refresh
// only some buffers, and the pictures the others hold are referenced by the frames after it (AV1 7.20).
void VulkanPacketParser::FillReferenceStateAV1(const VkParserAv1PictureData* pin, vk::video::dec::DecodePacket& packet) {
    packet.referenceCount = STD_VIDEO_AV1_NUM_REF_FRAMES;
    for (uint32_t inIdx = 0; inIdx < STD_VIDEO_AV1_NUM_REF_FRAMES; inIdx++) {
        const int32_t picIdx = pin->pic_idx[inIdx];
        vk::video::dec::PacketReference& entry = packet.references[inIdx];
        entry = vk::video::dec::PacketReference();
        entry.surface = (picIdx >= 0) ? static_cast<uint32_t>(picIdx) : vk::video::dec::NoSurface;
        entry.pAV1ReferenceInfo = &pin->dpbSlotInfos[inIdx];
    }
    const bool isKeyFrame = (pin->std_info.frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY);
    for (uint32_t name = 0; name < STD_VIDEO_AV1_REFS_PER_FRAME; name++) {
        packet.names.referenceNameEntries[name] = isKeyFrame ? -1 : static_cast<int8_t>(pin->ref_frame_idx[name]);
    }
}

// The VP9 reference state: the pictures of the eight reference frames and the three names. A key
// frame refreshes every buffer, so before it no picture stays a reference.
void VulkanPacketParser::FillReferenceStateVP9(const VkParserVp9PictureData* pin, vk::video::dec::DecodePacket& packet) {
    packet.referenceCount = 0;
    if (pin->stdPictureInfo.frame_type == STD_VIDEO_VP9_FRAME_TYPE_KEY) {
        return;
    }
    packet.referenceCount = STD_VIDEO_VP9_NUM_REF_FRAMES;
    for (uint32_t inIdx = 0; inIdx < STD_VIDEO_VP9_NUM_REF_FRAMES; inIdx++) {
        const int8_t picIdx = static_cast<int8_t>(pin->pic_idx[inIdx]);
        vk::video::dec::PacketReference& entry = packet.references[inIdx];
        entry = vk::video::dec::PacketReference();
        entry.surface = (picIdx >= 0) ? static_cast<uint32_t>(picIdx) : vk::video::dec::NoSurface;
    }
    for (uint32_t name = 0; name < STD_VIDEO_VP9_REFS_PER_FRAME; name++) {
        packet.names.referenceNameEntries[name] = static_cast<int8_t>(pin->ref_frame_idx[name]);
    }
}

bool VulkanPacketParser::DecodePicture(VkParserPictureData* pd, vkPicBuffBase* /*pVkPicBuff*/,
                                       VkParserDecodePictureInfo* pDecodePictureInfo) {
    bool bRet = false;

    // union {
    nvVideoH264PicParameters h264;
    nvVideoH265PicParameters hevc;
    nvVideoAV1PicParameters av1;
    nvVideoVP9PicParameters vp9;
    // };

    if (!pd->pCurrPic) {
        return false;
    }

    const uint32_t PicIdx = GetPicIdx(pd->pCurrPic);
    if (PicIdx >= MAX_FRM_CNT) {
        assert(0);
        return false;
    }

    VkParserPerFrameDecodeParameters pictureParams = VkParserPerFrameDecodeParameters();
    VkParserPerFrameDecodeParameters* pCurrFrameDecParams = &pictureParams;
    pCurrFrameDecParams->currPicIdx = PicIdx;
    pCurrFrameDecParams->numSlices = pd->numSlices;
    pCurrFrameDecParams->firstSliceIndex = pd->firstSliceIndex;
    pCurrFrameDecParams->bitstreamDataOffset = pd->bitstreamDataOffset;
    pCurrFrameDecParams->bitstreamDataLen = pd->bitstreamDataLen;
    pCurrFrameDecParams->bitstreamData = pd->bitstreamData;
    pCurrFrameDecParams->useInlinedPictureParameters = m_inlineSessionParameters;

    // The decode packet: the picture, its parameter sets and codec picture information, its reference
    // state and its bytes. The decode context assigns the DPB slots and binds the pictures to them.
    vk::video::dec::DecodePacket packet;

    pCurrFrameDecParams->decodeFrameInfo.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR;

    if (m_codecType == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
        const VkParserH264PictureData* const pin = &pd->CodecSpecific.h264;

        // Zeroed whole: an assignment from a value-initialized object copies only the named members,
        // and the unused bits of the Std flags words would keep what the stack held.
        memset(&h264, 0, sizeof(h264));

        VkVideoDecodeH264PictureInfoKHR* pPictureInfo = &h264.pictureInfo;
        StdVideoDecodeH264PictureInfo* pStdPictureInfo = &h264.stdPictureInfo;

        pCurrFrameDecParams->pStdPps = pin->pStdPps;
        pCurrFrameDecParams->pStdSps = pin->pStdSps;
        pCurrFrameDecParams->pStdVps = nullptr;

        // pDecodePictureInfo->videoFrameType = 0; // pd->CodecSpecific.h264.slice_type;
        //  FIXME: If mvcext is enabled.
        pDecodePictureInfo->viewId = pd->CodecSpecific.h264.mvcext.view_id;

        pPictureInfo->pStdPictureInfo = &h264.stdPictureInfo;

        pPictureInfo->sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR;

        if (m_inlineSessionParameters) {
            h264.inlineSessionParameters.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_INLINE_SESSION_PARAMETERS_INFO_KHR;
            h264.inlineSessionParameters.pNext = nullptr;
            h264.inlineSessionParameters.pStdSPS = pin->pStdSps->GetStdH264Sps();
            h264.inlineSessionParameters.pStdPPS = pin->pStdPps->GetStdH264Pps();
            pPictureInfo->pNext = &h264.inlineSessionParameters;
        }

        pCurrFrameDecParams->decodeFrameInfo.pNext = &h264.pictureInfo;

        pStdPictureInfo->pic_parameter_set_id = pin->pic_parameter_set_id;  // PPS ID
        pStdPictureInfo->seq_parameter_set_id = pin->seq_parameter_set_id;  // SPS ID;

        pStdPictureInfo->frame_num = (uint16_t)pin->frame_num;
        pPictureInfo->sliceCount = pd->numSlices;
        uint32_t maxSliceCount = 0;
        assert(pd->firstSliceIndex == 0);  // No slice and MV modes are supported yet
        pPictureInfo->pSliceOffsets = pd->bitstreamData->GetStreamMarkersPtr(pd->firstSliceIndex, maxSliceCount);
        assert(maxSliceCount == pd->numSlices);

        // Set in place: the flags word is zero, unused bits included.
        StdVideoDecodeH264PictureInfoFlags& currPicFlags = pStdPictureInfo->flags;
        currPicFlags.is_intra = (pd->intra_pic_flag != 0);
        // 0 = frame picture, 1 = field picture
        if (pd->field_pic_flag) {
            // 0 = top field, 1 = bottom field (ignored if field_pic_flag = 0)
            currPicFlags.field_pic_flag = true;
            if (pd->bottom_field_flag) {
                currPicFlags.bottom_field_flag = true;
            }
        }
        // Second field of a complementary field pair
        if (pd->second_field) {
            currPicFlags.complementary_field_pair = true;
        }
        // Frame is a reference frame
        if (pd->ref_pic_flag) {
            currPicFlags.is_reference = true;
        }
        if (!pd->field_pic_flag) {
            pStdPictureInfo->PicOrderCnt[0] = pin->CurrFieldOrderCnt[0];
            pStdPictureInfo->PicOrderCnt[1] = pin->CurrFieldOrderCnt[1];
        } else {
            pStdPictureInfo->PicOrderCnt[pd->bottom_field_flag] = pin->CurrFieldOrderCnt[pd->bottom_field_flag];
        }

        FillReferenceStateH264(pin, packet);

        // The setup reference information: the picture's frame_num, order counts and field.
        StdVideoDecodeH264ReferenceInfo* pSetupRefInfo = &h264.setupReferenceInfo;
        pSetupRefInfo->FrameNum = pStdPictureInfo->frame_num;
        pSetupRefInfo->PicOrderCnt[0] = pStdPictureInfo->PicOrderCnt[0];
        pSetupRefInfo->PicOrderCnt[1] = pStdPictureInfo->PicOrderCnt[1];
        pSetupRefInfo->flags.top_field_flag = pd->field_pic_flag ? !pd->bottom_field_flag : 0;
        pSetupRefInfo->flags.bottom_field_flag = pd->field_pic_flag ? pd->bottom_field_flag : 0;
        pSetupRefInfo->flags.used_for_long_term_reference = 0;
        pSetupRefInfo->flags.is_non_existing = 0;
        packet.setup.pStdReferenceInfo = pSetupRefInfo;

    } else if (m_codecType == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
        const VkParserHevcPictureData* const pin = &pd->CodecSpecific.hevc;
        memset(&hevc, 0, sizeof(hevc));
        VkVideoDecodeH265PictureInfoKHR* pPictureInfo = &hevc.pictureInfo;
        StdVideoDecodeH265PictureInfo* pStdPictureInfo = &hevc.stdPictureInfo;

        pCurrFrameDecParams->pStdPps = pin->pStdPps;
        pCurrFrameDecParams->pStdSps = pin->pStdSps;
        pCurrFrameDecParams->pStdVps = pin->pStdVps;

        pPictureInfo->sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR;

        if (m_inlineSessionParameters) {
            hevc.inlineSessionParameters.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_INLINE_SESSION_PARAMETERS_INFO_KHR;
            hevc.inlineSessionParameters.pNext = nullptr;
            hevc.inlineSessionParameters.pStdVPS = pin->pStdVps->GetStdH265Vps();
            hevc.inlineSessionParameters.pStdSPS = pin->pStdSps->GetStdH265Sps();
            hevc.inlineSessionParameters.pStdPPS = pin->pStdPps->GetStdH265Pps();
            pPictureInfo->pNext = &hevc.inlineSessionParameters;
        }

        pPictureInfo->pStdPictureInfo = &hevc.stdPictureInfo;
        pCurrFrameDecParams->decodeFrameInfo.pNext = &hevc.pictureInfo;

        // pDecodePictureInfo->videoFrameType = 0; // pd->CodecSpecific.hevc.SliceType;
        if (pd->CodecSpecific.hevc.mv_hevc_enable) {
            pDecodePictureInfo->viewId = pd->CodecSpecific.hevc.nuh_layer_id;
        } else {
            pDecodePictureInfo->viewId = 0;
        }

        pPictureInfo->sliceSegmentCount = pd->numSlices;
        uint32_t maxSliceCount = 0;
        assert(pd->firstSliceIndex == 0);  // No slice and MV modes are supported yet
        pPictureInfo->pSliceSegmentOffsets = pd->bitstreamData->GetStreamMarkersPtr(pd->firstSliceIndex, maxSliceCount);
        assert(maxSliceCount == pd->numSlices);

        pStdPictureInfo->pps_pic_parameter_set_id = pin->pic_parameter_set_id;          // PPS ID
        pStdPictureInfo->pps_seq_parameter_set_id = pin->seq_parameter_set_id;          // SPS ID
        pStdPictureInfo->sps_video_parameter_set_id = pin->vps_video_parameter_set_id;  // VPS ID

        // hevc->irapPicFlag = m_slh.nal_unit_type >= NUT_BLA_W_LP &&
        // m_slh.nal_unit_type <= NUT_CRA_NUT;
        pStdPictureInfo->flags.IrapPicFlag = pin->IrapPicFlag;  // Intra Random Access Point for current picture.
        // hevc->idrPicFlag = m_slh.nal_unit_type == NUT_IDR_W_RADL ||
        // m_slh.nal_unit_type == NUT_IDR_N_LP;
        pStdPictureInfo->flags.IdrPicFlag = pin->IdrPicFlag;  // Instantaneous Decoding Refresh for current picture.
        // The slice header's short_term_ref_pic_set_sps_flag: the picture's short-term reference
        // picture set is one of the SPS's, named by short_term_ref_pic_set_idx, rather than coded in
        // the slice (NumBitsForSTRefPicSetInSlice bits). An IDR picture has neither.
        pStdPictureInfo->flags.short_term_ref_pic_set_sps_flag = pin->IdrPicFlag ? 0 : pin->short_term_ref_pic_set_sps_flag;
        // Every decoded H.265 picture is marked as used for short-term reference (8.1.3), and
        // IsReference is what requests its reference picture setup (h265_decode.adoc).
        pStdPictureInfo->flags.IsReference = pd->ref_pic_flag;

        // NumBitsForShortTermRPSInSlice = s->sh.short_term_rps ?
        // s->sh.short_term_ref_pic_set_size : 0
        pStdPictureInfo->NumBitsForSTRefPicSetInSlice = pin->NumBitsForShortTermRPSInSlice;

        // NumDeltaPocsOfRefRpsIdx = s->sh.short_term_rps ?
        // s->sh.short_term_rps->rps_idx_num_delta_pocs : 0
        pStdPictureInfo->NumDeltaPocsOfRefRpsIdx = pin->NumDeltaPocsOfRefRpsIdx;
        pStdPictureInfo->PicOrderCntVal = pin->CurrPicOrderCntVal;

        FillReferenceStateH265(pin, packet);

        // The setup reference information: the picture's order count; a picture enters the DPB as a
        // short-term reference.
        StdVideoDecodeH265ReferenceInfo* pSetupRefInfo = &hevc.setupReferenceInfo;
        pSetupRefInfo->PicOrderCntVal = pStdPictureInfo->PicOrderCntVal;
        packet.setup.pStdReferenceInfo = pSetupRefInfo;

    } else if (m_codecType == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
        VkParserAv1PictureData* pin = &pd->CodecSpecific.av1;

        memset(&av1, 0, sizeof(av1));
        VkVideoDecodeAV1PictureInfoKHR* pPictureInfo = &av1.pictureInfo;
        av1.pictureInfo.pStdPictureInfo = &av1.stdPictureInfo;

        pCurrFrameDecParams->pStdPps = nullptr;
        pCurrFrameDecParams->pStdSps = pin->pStdSps;
        pCurrFrameDecParams->pStdVps = nullptr;

        FillReferenceStateAV1(pin, packet);

        // Each picture is coded at its own size, which changes inside the sequence: the frame's
        // upscaled width and its height (UpscaledWidth, FrameHeight), the size a reference keeps.
        packet.setup.codedExtent = {pin->upscaled_width, pin->frame_height};
        pDecodePictureInfo->displayWidth = pin->upscaled_width;
        pDecodePictureInfo->displayHeight = pin->frame_height;
        // The parser's setup reference information: what the buffers this picture refreshes save of
        // it (AV1 7.20), which later references of the picture carry.
        packet.setup.pStdReferenceInfo = &pin->setupSlotInfo;

        // @review: this field seems only useful for debug display, but since AV1 needs a dword, should probably change the
        // interface.
        // pDecodePictureInfo->videoFrameType = static_cast<uint16_t>(pin->frame_type);
        pDecodePictureInfo->viewId = 0;  // @review: Doesn't seem to be used in Vulkan?

        pPictureInfo->sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR;

        if (m_inlineSessionParameters) {
            av1.inlineSessionParameters.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_INLINE_SESSION_PARAMETERS_INFO_KHR;
            av1.inlineSessionParameters.pNext = nullptr;
            av1.inlineSessionParameters.pStdSequenceHeader = pin->pStdSps->GetStdAV1Sps();
            pPictureInfo->pNext = &av1.inlineSessionParameters;
        }

        pCurrFrameDecParams->decodeFrameInfo.pNext = &av1.pictureInfo;

        pPictureInfo->pTileOffsets = pin->tileOffsets;
        pPictureInfo->pTileSizes = pin->tileSizes;
        pPictureInfo->tileCount = pin->khr_info.tileCount;
        StdVideoDecodeAV1PictureInfo& hdr = av1.stdPictureInfo;

        memcpy(&hdr, &pin->std_info, sizeof(hdr));
        hdr.pTileInfo = &pin->tileInfo;
        hdr.pQuantization = &pin->quantization;
        hdr.pSegmentation = &pin->segmentation;
        hdr.pLoopFilter = &pin->loopFilter;
        hdr.pCDEF = &pin->CDEF;
        hdr.pLoopRestoration = &pin->loopRestoration;
        hdr.pGlobalMotion = &pin->globalMotion;
        hdr.pFilmGrain = &pin->filmGrain;

        pin->tileInfo.pWidthInSbsMinus1 = pin->width_in_sbs_minus_1;
        pin->tileInfo.pHeightInSbsMinus1 = pin->height_in_sbs_minus_1;
        pin->tileInfo.pMiColStarts = pin->MiColStarts;
        pin->tileInfo.pMiRowStarts = pin->MiRowStarts;

        pDecodePictureInfo->flags.applyFilmGrain = pin->std_info.flags.apply_grain;

    } else if (m_codecType == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) {
        VkParserVp9PictureData* pin = &pd->CodecSpecific.vp9;

        memset(&vp9, 0, sizeof(vp9));
        StdVideoDecodeVP9PictureInfo* pStdPicInfo = &vp9.stdPictureInfo;
        VkVideoDecodeVP9PictureInfoKHR* pVkPicInfo = &vp9.vkPictureInfo;

        // Copy std data and link pointers
        memcpy(pStdPicInfo, &pin->stdPictureInfo, sizeof(StdVideoDecodeVP9PictureInfo));
        memcpy(&vp9.stdColorConfig, &pin->stdColorConfig, sizeof(StdVideoVP9ColorConfig));
        pStdPicInfo->pColorConfig = &vp9.stdColorConfig;
        if (pStdPicInfo->flags.segmentation_enabled == 1) {
            memcpy(&vp9.stdSegment, &pin->stdSegmentation, sizeof(StdVideoVP9Segmentation));
            pStdPicInfo->pSegmentation = &vp9.stdSegment;
        }
        memcpy(&vp9.stdLoopFilter, &pin->stdLoopFilter, sizeof(StdVideoVP9LoopFilter));
        pStdPicInfo->pLoopFilter = &vp9.stdLoopFilter;

        pVkPicInfo->sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR;
        pVkPicInfo->pStdPictureInfo = pStdPicInfo;

        VkVideoDecodeInfoKHR* pKhrDecodeInfo = &pCurrFrameDecParams->decodeFrameInfo;
        pKhrDecodeInfo->sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR;
        pKhrDecodeInfo->pNext = pVkPicInfo;

        FillReferenceStateVP9(pin, packet);
        // Each picture is coded at its own size, the size a reference keeps.
        packet.setup.codedExtent = {pin->FrameWidth, pin->FrameHeight};

        // @review: this field seems only useful for debug display, but since AV1 needs a dword, should probably change the
        // interface.
        // pDecodePictureInfo->videoFrameType = static_cast<uint16_t>(pin->frame_type);
        pDecodePictureInfo->viewId = 0;  // @review: Doesn't seem to be used in Vulkan?

        pVkPicInfo->uncompressedHeaderOffset = pin->uncompressedHeaderOffset;
        pVkPicInfo->compressedHeaderOffset = pin->compressedHeaderOffset;
        pVkPicInfo->tilesOffset = pin->tilesOffset;

        // Use current frames with and height for display and writing to output
        pDecodePictureInfo->displayWidth = pin->FrameWidth;
        pDecodePictureInfo->displayHeight = pin->FrameHeight;
    }

    if ((m_codecType != VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) &&
        (m_codecType != VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR)) {
        pDecodePictureInfo->displayWidth = m_nvsi.nDisplayWidth;
        pDecodePictureInfo->displayHeight = m_nvsi.nDisplayHeight;
    }

    packet.picture.target = static_cast<vk::video::dec::SurfaceId>(pCurrFrameDecParams->currPicIdx);
    packet.picture.displayWidth = pDecodePictureInfo->displayWidth;
    packet.picture.displayHeight = pDecodePictureInfo->displayHeight;
    packet.picture.flags = pDecodePictureInfo->flags;
    packet.picture.frameSyncInfo = pDecodePictureInfo->frameSyncinfo;
    packet.picture.decodePicCount = pDecodePictureInfo->decodePicCount;
    packet.picture.timestamp = pDecodePictureInfo->timestamp;
    packet.picture.viewId = pDecodePictureInfo->viewId;

    packet.parameterSets.pVps = pCurrFrameDecParams->pStdVps;
    packet.parameterSets.pSps = pCurrFrameDecParams->pStdSps;
    packet.parameterSets.pPps = pCurrFrameDecParams->pStdPps;
    packet.parameterSets.inlineParameterSets = (pCurrFrameDecParams->useInlinedPictureParameters != 0);

    packet.pCodecPictureInfo = pCurrFrameDecParams->decodeFrameInfo.pNext;

    packet.bitstream.buffer = pCurrFrameDecParams->bitstreamData;
    packet.bitstream.offset = pCurrFrameDecParams->bitstreamDataOffset;
    packet.bitstream.size = pCurrFrameDecParams->bitstreamDataLen;
    packet.bitstream.firstSliceIndex = pCurrFrameDecParams->firstSliceIndex;
    packet.bitstream.sliceCount = pCurrFrameDecParams->numSlices;

    // The film-grain output: a picture of its own, held while the player takes the packet.
    vkPicBuffBase* pOutputPicture = nullptr;
    if (packet.picture.flags.applyFilmGrain) {
        pOutputPicture = m_pHandler->AcquirePicture();
        const int8_t outputIdx = GetPicIdx(pOutputPicture);
        if (outputIdx < 0) {
            if (pOutputPicture != nullptr) {
                pOutputPicture->Release();
            }
            nvParserErrorLog("No picture for the film-grain output of picture %u\n", PicIdx);
            return false;
        }
        packet.picture.output = static_cast<vk::video::dec::SurfaceId>(outputIdx);
    }

    vk::video::dec::ParserItem item;
    item.type = vk::video::dec::ParserItemType::Picture;
    item.pPacket = &packet;
    vk::video::dec::ParserItemResult itemResult;
    bRet = (m_pHandler->HandleItem(item, &itemResult) == VK_SUCCESS);
    if (itemResult.submit.slotsMapped) {
        HoldSlotPictures(itemResult.submit, GetPic(pd->pCurrPic));
    }
    if (pOutputPicture != nullptr) {
        pOutputPicture->Release();
    }
    return bRet;
}
}  // namespace NvVulkanDecoder

NVPARSER_EXPORT
VkResult CreateVulkanVideoPacketParser(const vk::video::dec::PacketParserCreateInfo& createInfo,
                                       VkSharedBaseObj<vk::video::dec::IPacketParser>& packetParser) {
    if (createInfo.pHandler == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    VkSharedBaseObj<NvVulkanDecoder::VulkanPacketParser> parser(new NvVulkanDecoder::VulkanPacketParser(createInfo));
    if (!parser) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    // CreateVulkanVideoDecodeParser refuses a codec it does not parse, and a Std version other than
    // the one it was built with.
    const VkResult result = parser->Initialize(createInfo);
    if (result != VK_SUCCESS) {
        return result;
    }

    packetParser = parser;
    return VK_SUCCESS;
}
