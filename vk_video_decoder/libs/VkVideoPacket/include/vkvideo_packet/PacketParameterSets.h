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
 * PacketParameterSets.h: the parameter sets of a decode packet, copied and recreated.
 *
 * A packet names its parameter sets by StdVideoPictureParametersSet objects, which belong to the
 * producer. CopyStdParameterSet() takes the Std structure such an object holds into a blob;
 * ReplayParameterSet is an object of the same interface built from such a blob, which a replay
 * hands the decoder as the parser handed it the original.
 */

#ifndef VKVIDEO_PACKET_PARAMETER_SETS_H_
#define VKVIDEO_PACKET_PARAMETER_SETS_H_

#include <cassert>
#include <cstdint>

#include "VkCodecUtils/VkVideoRefCountBase.h"
#include "vkvideo_packet/PacketBlob.h"
#include "vkvideo_parser/StdVideoPictureParametersSet.h"

namespace vk {
namespace video {
namespace packet {

// The name of a StdVideoPictureParametersSet::StdType in a trace.
const char* ParameterSetKindName(uint32_t stdType);

// Copies the Std structure the object holds. False for an object that holds none of its type.
bool CopyStdParameterSet(const StdVideoPictureParametersSet& set, Blob& blob);

// What a recording keeps of a parameter set object besides its Std structure.
struct ParameterSetIdentity {
    uint32_t stdType = 0;
    uint32_t parameterType = 0;
    uint32_t updateCount = 0;
    int32_t vpsId = -1;
    int32_t spsId = -1;
    int32_t ppsId = -1;
    // Which of the three ids the object reports as its own (GetVpsId and the others' isVps flags).
    uint32_t ownIdBits = 0;
};

ParameterSetIdentity IdentityOf(const StdVideoPictureParametersSet& set);

// A parameter set object recreated from a recording: the Std structure of the blob, with the ids,
// the type and the update count of the original. The decoder stores its session parameters object
// in client, as it does in the parser's objects.
class ReplayParameterSet : public StdVideoPictureParametersSet {
   public:
    ReplayParameterSet(const ParameterSetIdentity& identity, Blob&& blob);

    int32_t GetVpsId(bool& isVps) const override;
    int32_t GetSpsId(bool& isSps) const override;
    int32_t GetPpsId(bool& isPps) const override;

    const StdVideoH264SequenceParameterSet* GetStdH264Sps() const override;
    const StdVideoH264PictureParameterSet* GetStdH264Pps() const override;
    const StdVideoH265VideoParameterSet* GetStdH265Vps() const override;
    const StdVideoH265SequenceParameterSet* GetStdH265Sps() const override;
    const StdVideoH265PictureParameterSet* GetStdH265Pps() const override;
    const StdVideoAV1SequenceHeader* GetStdAV1Sps() const override;

    const char* GetRefClassId() const override { return kClassId; }

    bool GetClientObject(VkSharedBaseObj<VkVideoRefCountBase>& clientObject) const override {
        clientObject = client;
        return !!clientObject;
    }
    void ReleaseClientObject() override { client = nullptr; }

    VkSharedBaseObj<VkVideoRefCountBase> client;

   private:
    static const char kClassId[];

    const void* Std(uint32_t stdType) const;

    ParameterSetIdentity m_identity;
    Blob m_blob;
};

}  // namespace packet
}  // namespace video
}  // namespace vk

#endif  // VKVIDEO_PACKET_PARAMETER_SETS_H_
