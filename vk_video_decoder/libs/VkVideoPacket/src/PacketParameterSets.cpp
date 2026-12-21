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

#include "vkvideo_packet/PacketParameterSets.h"

#include <utility>

namespace vk {
namespace video {
namespace packet {

const char* ParameterSetKindName(uint32_t stdType) {
    switch (stdType) {
        case StdVideoPictureParametersSet::TYPE_H264_SPS:
            return "h264-sps";
        case StdVideoPictureParametersSet::TYPE_H264_PPS:
            return "h264-pps";
        case StdVideoPictureParametersSet::TYPE_H265_VPS:
            return "h265-vps";
        case StdVideoPictureParametersSet::TYPE_H265_SPS:
            return "h265-sps";
        case StdVideoPictureParametersSet::TYPE_H265_PPS:
            return "h265-pps";
        case StdVideoPictureParametersSet::TYPE_AV1_SPS:
            return "av1-sequence";
        default:
            return "unknown";
    }
}

bool CopyStdParameterSet(const StdVideoPictureParametersSet& set, Blob& blob) {
    switch (set.GetStdType()) {
        case StdVideoPictureParametersSet::TYPE_H264_SPS:
            return CopyParameterSet(ParameterSetKind::H264Sps, set.GetStdH264Sps(), blob);
        case StdVideoPictureParametersSet::TYPE_H264_PPS:
            return CopyParameterSet(ParameterSetKind::H264Pps, set.GetStdH264Pps(), blob);
        case StdVideoPictureParametersSet::TYPE_H265_VPS:
            return CopyParameterSet(ParameterSetKind::H265Vps, set.GetStdH265Vps(), blob);
        case StdVideoPictureParametersSet::TYPE_H265_SPS:
            return CopyParameterSet(ParameterSetKind::H265Sps, set.GetStdH265Sps(), blob);
        case StdVideoPictureParametersSet::TYPE_H265_PPS:
            return CopyParameterSet(ParameterSetKind::H265Pps, set.GetStdH265Pps(), blob);
        case StdVideoPictureParametersSet::TYPE_AV1_SPS:
            return CopyParameterSet(ParameterSetKind::Av1SequenceHeader, set.GetStdAV1Sps(), blob);
    }
    return false;
}

ParameterSetIdentity IdentityOf(const StdVideoPictureParametersSet& set) {
    ParameterSetIdentity identity;
    identity.stdType = static_cast<uint32_t>(set.GetStdType());
    identity.parameterType = static_cast<uint32_t>(set.GetParameterType());
    identity.updateCount = set.GetUpdateSequenceCount();
    bool own = false;
    identity.vpsId = set.GetVpsId(own);
    identity.ownIdBits |= own ? 1u : 0u;
    own = false;
    identity.spsId = set.GetSpsId(own);
    identity.ownIdBits |= own ? 2u : 0u;
    own = false;
    identity.ppsId = set.GetPpsId(own);
    identity.ownIdBits |= own ? 4u : 0u;
    return identity;
}

const char ReplayParameterSet::kClassId[] = "ReplayParameterSet";

ReplayParameterSet::ReplayParameterSet(const ParameterSetIdentity& identity, Blob&& blob)
    : StdVideoPictureParametersSet(static_cast<StdType>(identity.stdType), static_cast<ParameterType>(identity.parameterType),
                                   kClassId, identity.updateCount),
      m_identity(identity),
      m_blob(std::move(blob)) {
    m_blob.Resolve();
}

int32_t ReplayParameterSet::GetVpsId(bool& isVps) const {
    isVps = (m_identity.ownIdBits & 1u) != 0;
    return m_identity.vpsId;
}

int32_t ReplayParameterSet::GetSpsId(bool& isSps) const {
    isSps = (m_identity.ownIdBits & 2u) != 0;
    return m_identity.spsId;
}

int32_t ReplayParameterSet::GetPpsId(bool& isPps) const {
    isPps = (m_identity.ownIdBits & 4u) != 0;
    return m_identity.ppsId;
}

const void* ReplayParameterSet::Std(uint32_t stdType) const { return (m_identity.stdType == stdType) ? m_blob.Root() : nullptr; }

const StdVideoH264SequenceParameterSet* ReplayParameterSet::GetStdH264Sps() const {
    return static_cast<const StdVideoH264SequenceParameterSet*>(Std(TYPE_H264_SPS));
}
const StdVideoH264PictureParameterSet* ReplayParameterSet::GetStdH264Pps() const {
    return static_cast<const StdVideoH264PictureParameterSet*>(Std(TYPE_H264_PPS));
}
const StdVideoH265VideoParameterSet* ReplayParameterSet::GetStdH265Vps() const {
    return static_cast<const StdVideoH265VideoParameterSet*>(Std(TYPE_H265_VPS));
}
const StdVideoH265SequenceParameterSet* ReplayParameterSet::GetStdH265Sps() const {
    return static_cast<const StdVideoH265SequenceParameterSet*>(Std(TYPE_H265_SPS));
}
const StdVideoH265PictureParameterSet* ReplayParameterSet::GetStdH265Pps() const {
    return static_cast<const StdVideoH265PictureParameterSet*>(Std(TYPE_H265_PPS));
}
const StdVideoAV1SequenceHeader* ReplayParameterSet::GetStdAV1Sps() const {
    return static_cast<const StdVideoAV1SequenceHeader*>(Std(TYPE_AV1_SPS));
}

}  // namespace packet
}  // namespace video
}  // namespace vk
