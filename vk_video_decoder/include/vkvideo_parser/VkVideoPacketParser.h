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
 * VkVideoPacketParser.h: NvVideoParser as a client of the decode context, the role a VA-API
 * application has for a VA driver.
 *
 * The packet parser takes the stream's bytes and hands its player one item at a time, in stream
 * order: a sequence that starts or changes, a parameter set, a decode packet per picture
 * (VkVideoDecodePacket.h), and the pictures to show, in display order. The parser runs the codec's
 * DPB process and decides output order; the player owns the decode context, the pictures and the
 * display.
 *
 * Each item is handed over while the parser is parsing, and is valid for that call only. The answer
 * to a sequence, whether the player accepts it and how many pictures it keeps, decides what the
 * parser does with the pictures that follow, so the parser waits for it.
 */

#ifndef VK_VIDEO_PACKET_PARSER_H_
#define VK_VIDEO_PACKET_PARSER_H_

#include <cstdint>

#include "VkCodecUtils/VkVideoRefCountBase.h"
#include "VkVideoDecodeDevice.h"
#include "VkVideoDecodePacket.h"
#include "VulkanVideoParserIf.h"
#include "VulkanVideoParserParams.h"
#include "NvVideoParser/nvVulkanVideoParser.h"

class StdVideoPictureParametersSet;
class vkPicBuffBase;

namespace vk {
namespace video {
namespace dec {

enum class ParserItemType : uint32_t {
    // A sequence starts, or the current one changes: pFormat. The player configures its decode
    // context with it (IDecodeContext::Configure) and answers with the number of pictures it keeps,
    // or refuses it.
    Sequence,
    // A parameter set is new, or replaces one with the same id: pParameterSet.
    ParameterSet,
    // A picture to decode: pPacket. Its surfaces are the pictures the player's pool gave the parser.
    // An AV1 picture that applies film grain names its output (PacketPicture::output): a second
    // picture of the pool, which the parser gives back once the player has taken the packet. A
    // player that shows the output keeps its own reference to it.
    Picture,
    // A decoded picture to show, in display order: surface and timestamp. The surface is the
    // picture's target; a player shows the film-grain output its packet named.
    Output,
};

struct ParserItem {
    ParserItemType type = ParserItemType::Picture;

    // Sequence: the format the parser detected.
    const DecodeFormat* pFormat = nullptr;

    // ParameterSet: the set, and the object the player keeps for it, which the parser stores with the
    // set: the decode context's session parameters that hold it.
    VkSharedBaseObj<StdVideoPictureParametersSet>* pParameterSet = nullptr;
    VkSharedBaseObj<VkVideoRefCountBase>* pParameterSetClient = nullptr;

    // Picture.
    const DecodePacket* pPacket = nullptr;

    // Output.
    SurfaceId surface = NoSurface;
    VkVideotimestamp timestamp = 0;
};

struct ParserItemResult {
    // Sequence: what the decode context reported. pictureCount is the number of pictures the player
    // keeps for the sequence, at least the format's minPictureCount. An error result refuses the
    // sequence, and the parser decodes nothing of it.
    ConfigureResult configure;
    // Picture: what the decode context reported for the packet.
    SubmitResult submit;
};

// The player: it takes the parser's items, and gives the parser its pictures and bitstream buffers.
class IParserItemHandler {
   public:
    // Takes one item. An error refuses a sequence, a parameter set or a picture, or reports that a
    // picture cannot be shown; the parser then skips the picture's display.
    virtual VkResult HandleItem(const ParserItem& item, ParserItemResult* pResult) = 0;

    // A free picture of the player's pool for the parser's next picture, with a reference the parser
    // releases when it no longer holds the picture; nullptr when none is free.
    virtual vkPicBuffBase* AcquirePicture() = 0;

    // A buffer the parser writes the stream's bytes into, at least size bytes, with its first
    // initializeBufferMemorySize bytes copied from pInitializeBufferMemory. Returns its size.
    virtual VkDeviceSize AcquireBitstreamBuffer(VkDeviceSize size, VkDeviceSize minBitstreamBufferOffsetAlignment,
                                                VkDeviceSize minBitstreamBufferSizeAlignment,
                                                const uint8_t* pInitializeBufferMemory, VkDeviceSize initializeBufferMemorySize,
                                                VkSharedBaseObj<VulkanBitstreamBuffer>& bitstreamBuffer) = 0;

   protected:
    virtual ~IParserItemHandler() {}
};

struct PacketParserCreateInfo {
    VkVideoCodecOperationFlagBitsKHR codec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    // The codec's Std extension version the player was built with; the parser refuses another.
    const VkExtensionProperties* pStdExtensionVersion = nullptr;
    // The handler outlives the parser: the parser holds pictures of the handler's pool until it is
    // destroyed.
    IParserItemHandler* pHandler = nullptr;
    // Receives the parser's messages, each formatted, with the format "%s".
    nvParserLogFuncType pLogFunc = nullptr;
    uint32_t defaultMinBufferSize = 2 * 1024 * 1024;
    uint32_t bufferOffsetAlignment = 256;
    uint32_t bufferSizeAlignment = 256;
    // The clock of the stream's timestamps; 0 for 10 MHz.
    uint64_t clockRate = 0;
    uint32_t errorThreshold = 0;
    // The packets chain the parameter sets inline (VK_KHR_video_maintenance2) instead of naming
    // session parameters.
    bool inlineSessionParameters = false;
};

class IPacketParser : public VkVideoRefCountBase {
   public:
    // Parses the packet's bytes and hands the items they complete to the handler. With
    // doPartialParsing, returns after the first picture it decodes or shows; pParsedBytes then says
    // how many bytes it took.
    virtual VkResult Parse(const VkParserSourceDataPacket* pPacket, size_t* pParsedBytes, bool doPartialParsing = false) = 0;

    // The units of the stream the parser has refused (VulkanVideoDecodeParser::GetRefusedUnitCount).
    virtual uint64_t GetRefusedUnitCount() const = 0;
    // The pictures the parser has dropped for a coding tool Vulkan Video cannot decode
    // (VulkanVideoDecodeParser::GetUnsupportedPictureCount).
    virtual uint64_t GetUnsupportedPictureCount() const = 0;

    virtual ~IPacketParser() {}
};

}  // namespace dec
}  // namespace video
}  // namespace vk

NVPARSER_EXPORT
VkResult CreateVulkanVideoPacketParser(const vk::video::dec::PacketParserCreateInfo& createInfo,
                                       VkSharedBaseObj<vk::video::dec::IPacketParser>& packetParser);

#endif  // VK_VIDEO_PACKET_PARSER_H_
