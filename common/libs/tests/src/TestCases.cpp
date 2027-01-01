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

#include "TestCases.h"

#include <algorithm>

namespace vkfilter_test {
namespace TestCases {

// =============================================================================
// Helper to create RGBA to YCbCr test config
// =============================================================================
static TestCaseConfig createRGBA2YCbCr(const char* name, TestFormat outputFormat,
                                       VkSamplerYcbcrModelConversion model = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                                       VkSamplerYcbcrRange range = VK_SAMPLER_YCBCR_RANGE_ITU_FULL,
                                       uint32_t width = 1920, uint32_t height = 1080) {
    TestCaseConfig config;
    config.name = name;
    config.filterType = VulkanFilterYuvCompute::RGBA2YCBCR;
    config.ycbcrModel = model;
    config.ycbcrRange = range;
    
    config.inputs.push_back({
        .format = TestFormat::RGBA8,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = width,
        .height = height,
        .generateTestPattern = true,
        .validateOutput = false
    });
    
    config.outputs.push_back({
        .format = outputFormat,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = width,
        .height = height,
        .generateTestPattern = false,
        .validateOutput = true
    });
    
    return config;
}

// =============================================================================
// Helper to create YCbCr to RGBA test config
// =============================================================================
static TestCaseConfig createYCbCr2RGBA(const char* name, TestFormat inputFormat,
                                       VkSamplerYcbcrModelConversion model = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                                       VkSamplerYcbcrRange range = VK_SAMPLER_YCBCR_RANGE_ITU_FULL,
                                       uint32_t width = 1920, uint32_t height = 1080) {
    TestCaseConfig config;
    config.name = name;
    config.filterType = VulkanFilterYuvCompute::YCBCR2RGBA;
    config.ycbcrModel = model;
    config.ycbcrRange = range;
    
    config.inputs.push_back({
        .format = inputFormat,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = width,
        .height = height,
        .generateTestPattern = true,
        .validateOutput = false
    });
    
    config.outputs.push_back({
        .format = TestFormat::RGBA8,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = width,
        .height = height,
        .generateTestPattern = false,
        .validateOutput = true
    });
    
    return config;
}

// =============================================================================
// Helper to create YCbCr copy test config
// =============================================================================
static TestCaseConfig createYCbCrCopy(const char* name, TestFormat format,
                                      uint32_t width = 1920, uint32_t height = 1080) {
    TestCaseConfig config;
    config.name = name;
    config.filterType = VulkanFilterYuvCompute::YCBCRCOPY;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = format,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = width,
        .height = height,
        .generateTestPattern = true,
        .validateOutput = false
    });
    
    config.outputs.push_back({
        .format = format,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = width,
        .height = height,
        .generateTestPattern = false,
        .validateOutput = true
    });
    
    return config;
}

// =============================================================================
// Helper to create YCbCr clear test config
// =============================================================================
static TestCaseConfig createYCbCrClear(const char* name, TestFormat format,
                                       uint32_t width = 1920, uint32_t height = 1080) {
    TestCaseConfig config;
    config.name = name;
    config.filterType = VulkanFilterYuvCompute::YCBCRCLEAR;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = format,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = width,
        .height = height,
        .generateTestPattern = false,
        .validateOutput = false
    });
    
    config.outputs.push_back({
        .format = format,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = width,
        .height = height,
        .generateTestPattern = false,
        .validateOutput = true
    });
    
    return config;
}

// =============================================================================
// RGBA to YCbCr Conversion Tests (All 8 YCbCr formats)
// =============================================================================

// 4:2:0 formats
TestCaseConfig TC001_RGBA_to_NV12() {
    return createRGBA2YCbCr("TC001_RGBA_to_NV12", TestFormat::NV12);
}

// Linear on BOTH sides, which is what makes this the suite's positive control.
//
// With optimal tiling the harness can neither upload the input pattern nor read the
// output back, so the CPU reference model has nothing to compare against and the case
// is reported as unvalidated. Linear tiling is mapped directly on both sides, so this
// case actually exercises the shader: input pattern in, filter runs, output compared
// against convertRGBAtoNV12() to within the configured tolerance.
//
// Keep at least one linear case in every suite. Without one, a suite of
// optimal-tiled cases reports only that submission did not error, which is
// indistinguishable from a suite that checks nothing.
// Linear 4:2:2 control. This is the case that verifies the block ratio and the
// dispatch: a hard-wired 2x2 block against a (w/2, h) dispatch leaves the
// bottom half of the 4:2:2 chroma plane unwritten, which a PSNR comparison
// against convertRGBAtoNV16() catches and a "did it submit" check does not.
TestCaseConfig TC005L_RGBA_to_NV16_Linear() {
    TestCaseConfig config = createRGBA2YCbCr("TC005L_RGBA_to_NV16_Linear",
                                             TestFormat::NV16,
                                             VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                                             VK_SAMPLER_YCBCR_RANGE_ITU_FULL,
                                             256, 256);
    config.inputs[0].tiling  = TilingMode::Linear;
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

// Linear 4:4:4 control. Complements the 4:2:2 case: 4:4:4 dispatches one thread per
// pixel and 4:2:2 one per two pixels, so both ratios need a validated case to pin the
// block size against the dispatch grid.
TestCaseConfig TC007L_RGBA_to_YUV444_Linear() {
    TestCaseConfig config = createRGBA2YCbCr("TC007L_RGBA_to_YUV444_Linear",
                                             TestFormat::YUV444,
                                             VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                                             VK_SAMPLER_YCBCR_RANGE_ITU_FULL,
                                             256, 256);
    config.inputs[0].tiling  = TilingMode::Linear;
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

TestCaseConfig TC001L_RGBA_to_NV12_Linear() {
    // Same model/range as TC001 so tiling is the ONLY difference between them; otherwise
    // a mismatch here cannot be attributed to the thing under test.
    TestCaseConfig config = createRGBA2YCbCr("TC001L_RGBA_to_NV12_Linear",
                                             TestFormat::NV12,
                                             VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                                             VK_SAMPLER_YCBCR_RANGE_ITU_FULL,
                                             256, 256);
    config.inputs[0].tiling  = TilingMode::Linear;
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

// Linear narrow-range controls. Every other validated case runs ITU_FULL, and full range
// is the one setting under which an ignored range flag is indistinguishable from a
// correct one -- so without these two, a shader that drops the range request entirely
// passes the whole suite. They fail the moment it does: narrow range means
// Y[16,235] / Cb,Cr[16,240] instead of [0,255], a systematic ~16-20/255 offset.
//
// 4:2:0 and 4:4:4 rather than all three subsamplings: the range map is affine, so it
// commutes with the chroma box filter, and 4:2:2 could not disagree with 4:2:0 about it.
// What does differ is averaged-chroma (4:2:0) versus pass-through chroma (4:4:4).
TestCaseConfig TC031L_RGBA_to_NV12_LimitedRange_Linear() {
    TestCaseConfig config = createRGBA2YCbCr("TC031L_RGBA_to_NV12_LimitedRange_Linear",
                                             TestFormat::NV12,
                                             VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                                             VK_SAMPLER_YCBCR_RANGE_ITU_NARROW,
                                             256, 256);
    config.inputs[0].tiling  = TilingMode::Linear;
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

TestCaseConfig TC034L_RGBA_to_YUV444_LimitedRange_Linear() {
    TestCaseConfig config = createRGBA2YCbCr("TC034L_RGBA_to_YUV444_LimitedRange_Linear",
                                             TestFormat::YUV444,
                                             VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                                             VK_SAMPLER_YCBCR_RANGE_ITU_NARROW,
                                             256, 256);
    config.inputs[0].tiling  = TilingMode::Linear;
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

TestCaseConfig TC002_RGBA_to_P010() {
    return createRGBA2YCbCr("TC002_RGBA_to_P010", TestFormat::P010);
}

TestCaseConfig TC003_RGBA_to_P012() {
    return createRGBA2YCbCr("TC003_RGBA_to_P012", TestFormat::P012);
}

TestCaseConfig TC004_RGBA_to_I420() {
    return createRGBA2YCbCr("TC004_RGBA_to_I420", TestFormat::I420);
}

// 4:2:2 formats
TestCaseConfig TC005_RGBA_to_NV16() {
    return createRGBA2YCbCr("TC005_RGBA_to_NV16", TestFormat::NV16);
}

TestCaseConfig TC006_RGBA_to_P210() {
    return createRGBA2YCbCr("TC006_RGBA_to_P210", TestFormat::P210);
}

// P212 is the exact 12-bit counterpart of TC006/TC015's P210: same 2-plane 4:2:2 layout,
// same 16-bit container, same R16/R16G16 plane views -- only the X4-vs-X6 padding differs.
// It is here because requesting this format as a compute-filter output HANGS the GPU in TRV
// Running it in this harness is safe: isFormatSupported() does a per-plane
// feature check AND an image-level vkGetPhysicalDeviceImageFormatProperties for the exact
// image, and reports the case "unvalidated" rather than submitting work that wedges the GPU.
TestCaseConfig TC006b_RGBA_to_P212() {
    return createRGBA2YCbCr("TC006b_RGBA_to_P212", TestFormat::P212);
}

// 4:4:4 formats
TestCaseConfig TC007_RGBA_to_YUV444() {
    return createRGBA2YCbCr("TC007_RGBA_to_YUV444", TestFormat::YUV444);
}

TestCaseConfig TC008_RGBA_to_Y410() {
    return createRGBA2YCbCr("TC008_RGBA_to_Y410", TestFormat::Y410);
}

// =============================================================================
// YCbCr to RGBA Conversion Tests (All 8 YCbCr formats)
// =============================================================================

// 4:2:0 formats
TestCaseConfig TC010_NV12_to_RGBA() {
    return createYCbCr2RGBA("TC010_NV12_to_RGBA", TestFormat::NV12);
}

TestCaseConfig TC011_P010_to_RGBA() {
    return createYCbCr2RGBA("TC011_P010_to_RGBA", TestFormat::P010);
}

TestCaseConfig TC012_P012_to_RGBA() {
    return createYCbCr2RGBA("TC012_P012_to_RGBA", TestFormat::P012);
}

TestCaseConfig TC013_I420_to_RGBA() {
    return createYCbCr2RGBA("TC013_I420_to_RGBA", TestFormat::I420);
}

// 4:2:2 formats
TestCaseConfig TC014_NV16_to_RGBA() {
    return createYCbCr2RGBA("TC014_NV16_to_RGBA", TestFormat::NV16);
}

TestCaseConfig TC015_P210_to_RGBA() {
    return createYCbCr2RGBA("TC015_P210_to_RGBA", TestFormat::P210);
}

TestCaseConfig TC015b_P212_to_RGBA() {
    return createYCbCr2RGBA("TC015b_P212_to_RGBA", TestFormat::P212);
}

// 4:4:4 formats
TestCaseConfig TC016_YUV444_to_RGBA() {
    return createYCbCr2RGBA("TC016_YUV444_to_RGBA", TestFormat::YUV444);
}

TestCaseConfig TC017_Y410_to_RGBA() {
    return createYCbCr2RGBA("TC017_Y410_to_RGBA", TestFormat::Y410);
}

// Limited (narrow) range: Cb and Cr centred on 128 (8-bit) or 512 (10-bit), each with its own matrix.
TestCaseConfig TC018_NV12_to_RGBA_LimitedRange() {
    return createYCbCr2RGBA("TC018_NV12_to_RGBA_LimitedRange", TestFormat::NV12, VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_NARROW);
}

TestCaseConfig TC018b_P010_to_RGBA_LimitedRange() {
    return createYCbCr2RGBA("TC018b_P010_to_RGBA_LimitedRange", TestFormat::P010, VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601,
                            VK_SAMPLER_YCBCR_RANGE_ITU_NARROW);
}

TestCaseConfig TC018c_I420_to_RGBA_LimitedRange() {
    return createYCbCr2RGBA("TC018c_I420_to_RGBA_LimitedRange", TestFormat::I420, VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020,
                            VK_SAMPLER_YCBCR_RANGE_ITU_NARROW);
}

// =============================================================================
// Color Primaries Tests (BT.601, BT.709, BT.2020)
// =============================================================================

TestCaseConfig TC020_RGBA_to_NV12_BT601() {
    return createRGBA2YCbCr("TC020_RGBA_to_NV12_BT601", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601);
}

TestCaseConfig TC021_RGBA_to_NV12_BT709() {
    return createRGBA2YCbCr("TC021_RGBA_to_NV12_BT709", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709);
}

TestCaseConfig TC022_RGBA_to_NV12_BT2020() {
    return createRGBA2YCbCr("TC022_RGBA_to_NV12_BT2020", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020);
}

TestCaseConfig TC023_RGBA_to_P010_BT601() {
    return createRGBA2YCbCr("TC023_RGBA_to_P010_BT601", TestFormat::P010,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601);
}

TestCaseConfig TC024_RGBA_to_P010_BT709() {
    return createRGBA2YCbCr("TC024_RGBA_to_P010_BT709", TestFormat::P010,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709);
}

TestCaseConfig TC025_RGBA_to_P010_BT2020() {
    return createRGBA2YCbCr("TC025_RGBA_to_P010_BT2020", TestFormat::P010,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020);
}

// =============================================================================
// Range Tests (Full vs Limited)
// =============================================================================

TestCaseConfig TC030_RGBA_to_NV12_FullRange() {
    return createRGBA2YCbCr("TC030_RGBA_to_NV12_FullRange", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL);
}

TestCaseConfig TC031_RGBA_to_NV12_LimitedRange() {
    return createRGBA2YCbCr("TC031_RGBA_to_NV12_LimitedRange", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_NARROW);
}

TestCaseConfig TC032_RGBA_to_P010_FullRange() {
    return createRGBA2YCbCr("TC032_RGBA_to_P010_FullRange", TestFormat::P010,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL);
}

TestCaseConfig TC033_RGBA_to_P010_LimitedRange() {
    return createRGBA2YCbCr("TC033_RGBA_to_P010_LimitedRange", TestFormat::P010,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_NARROW);
}

// =============================================================================
// YCbCr Copy Tests (Same format in → out)
// =============================================================================

TestCaseConfig TC040_YCbCrCopy_NV12() {
    return createYCbCrCopy("TC040_YCbCrCopy_NV12", TestFormat::NV12);
}

TestCaseConfig TC041_YCbCrCopy_P010() {
    return createYCbCrCopy("TC041_YCbCrCopy_P010", TestFormat::P010);
}

TestCaseConfig TC042_YCbCrCopy_I420() {
    return createYCbCrCopy("TC042_YCbCrCopy_I420", TestFormat::I420);
}

TestCaseConfig TC043_YCbCrCopy_NV16() {
    return createYCbCrCopy("TC043_YCbCrCopy_NV16", TestFormat::NV16);
}

TestCaseConfig TC044_YCbCrCopy_YUV444() {
    return createYCbCrCopy("TC044_YCbCrCopy_YUV444", TestFormat::YUV444);
}

// =============================================================================
// 2x2 Subsampled Output Tests (FilterTestApp::runSubsampledTest)
// =============================================================================

// How far past the picture an output is written, as the encoder writes its pictures
// (--pictureRowColReplication): not at all, one row and column, or up to the
// granularity, bounded by the image.
enum class SubsampledMargin { Unwritten, OneRowAndColumn, ToGranularity };

static uint32_t alignUp(uint32_t value, uint32_t alignment) {
    return ((value + alignment - 1) / alignment) * alignment;
}

// A picture of coded extent codedWidth x codedHeight in images aligned to |granularity|,
// written by |filterType| into the main output and, in the same dispatch, into the 2x2
// subsampled output whose planes |subsampledFlags| selects. The main output and the
// subsampled picture (ceil(w/2) x ceil(h/2), in an image rounded up to whole chroma
// samples and to the granularity) are each written with |margin|.
static TestCaseConfig createSubsampled(const char* name,
                                       VulkanFilterYuvCompute::FilterType filterType,
                                       TestFormat inFormat, TestFormat outFormat,
                                       uint32_t codedWidth, uint32_t codedHeight,
                                       uint32_t granularity, uint32_t subsampledFlags,
                                       SubsampledMargin margin) {
    TestCaseConfig config;
    config.name = name;
    config.filterType = filterType;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    config.filterFlags = subsampledFlags | VulkanFilterYuvCompute::FLAG_ENABLE_ROW_COLUMN_REPLICATION_ALL;
    config.subsampledOutputTest = true;

    auto written = [margin, granularity](uint32_t coded, uint32_t image) {
        switch (margin) {
            case SubsampledMargin::OneRowAndColumn:         return std::min(coded + 1, image);
            case SubsampledMargin::ToGranularity: return std::min(alignUp(coded, granularity), image);
            default:                            return coded;
        }
    };

    const uint32_t imageWidth  = alignUp(codedWidth,  std::max(granularity, 2u));
    const uint32_t imageHeight = alignUp(codedHeight, std::max(granularity, 2u));
    TestIOSlot input{};
    input.format = inFormat;
    input.width = imageWidth;
    input.height = imageHeight;
    input.codedWidth = codedWidth;
    input.codedHeight = codedHeight;
    input.generateTestPattern = true;
    config.inputs.push_back(input);

    TestIOSlot output = input;
    output.format = outFormat;
    output.codedWidth = written(codedWidth, imageWidth);
    output.codedHeight = written(codedHeight, imageHeight);
    output.generateTestPattern = false;
    output.validateOutput = true;
    config.outputs.push_back(output);

    TestIOSlot subsampled = output;
    if ((subsampledFlags & VulkanFilterYuvCompute::FLAG_ENABLE_CBCR_SUBSAMPLING) != 0) {
        const uint32_t pictureWidth  = (codedWidth  + 1) / 2;
        const uint32_t pictureHeight = (codedHeight + 1) / 2;
        subsampled.width  = alignUp(alignUp(pictureWidth,  2), std::max(granularity, 1u));
        subsampled.height = alignUp(alignUp(pictureHeight, 2), std::max(granularity, 1u));
        subsampled.codedWidth  = written(pictureWidth,  subsampled.width);
        subsampled.codedHeight = written(pictureHeight, subsampled.height);
    } else {
        // The NVIDIA AQ map library's luma image: one sample per 2x2 block of the main output.
        subsampled.width  = alignUp((imageWidth  + 1) / 2, 2);
        subsampled.height = alignUp((imageHeight + 1) / 2, 2);
        subsampled.codedWidth  = (output.codedWidth  + 1) / 2;
        subsampled.codedHeight = (output.codedHeight + 1) / 2;
    }
    config.outputs.push_back(subsampled);
    return config;
}

static constexpr uint32_t kSubsampleY = VulkanFilterYuvCompute::FLAG_ENABLE_Y_SUBSAMPLING;
static constexpr uint32_t kSubsampleCbCr = VulkanFilterYuvCompute::FLAG_ENABLE_CBCR_SUBSAMPLING;
static constexpr uint32_t kSubsampleYCbCr = kSubsampleY | kSubsampleCbCr;

// Y only: the luma image of the NVIDIA AQ map library.
TestCaseConfig TC045_Subsampled_Y_NV12() {
    return createSubsampled("TC045_Subsampled_Y_NV12", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::NV12, TestFormat::NV12, 1920, 1080, 2, kSubsampleY, SubsampledMargin::Unwritten);
}

// 10-bit, an odd picture whose main output is written up to its 16-aligned image.
TestCaseConfig TC046_Subsampled_Y_P010_Odd() {
    return createSubsampled("TC046_Subsampled_Y_P010_Odd", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::P010, TestFormat::P010, 1921, 1081, 16, kSubsampleY,
                            SubsampledMargin::ToGranularity);
}

// CbCr only: the luma plane of the subsampled image keeps its contents.
TestCaseConfig TC047_Subsampled_CbCr_NV12_OddHalf() {
    return createSubsampled("TC047_Subsampled_CbCr_NV12_OddHalf", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::NV12, TestFormat::NV12, 1922, 1082, 16, kSubsampleCbCr,
                            SubsampledMargin::Unwritten);
}

// Y'CbCr: the downsampled pictures of the encoder.
TestCaseConfig TC048_Subsampled_YCbCr_NV12() {
    return createSubsampled("TC048_Subsampled_YCbCr_NV12", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::NV12, TestFormat::NV12, 1920, 1080, 2, kSubsampleYCbCr,
                            SubsampledMargin::Unwritten);
}

// The smallest picture: 2x2, subsampled to one luma and one chroma sample.
TestCaseConfig TC049_Subsampled_YCbCr_NV12_2x2() {
    return createSubsampled("TC049_Subsampled_YCbCr_NV12_2x2", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::NV12, TestFormat::NV12, 2, 2, 2, kSubsampleYCbCr,
                            SubsampledMargin::Unwritten);
}

// 1922x1082 in 1936x1088 images, 961x541 in 976x544: both written up to the granularity.
TestCaseConfig TC052_Subsampled_YCbCr_NV12_MarginGranularity() {
    return createSubsampled("TC052_Subsampled_YCbCr_NV12_MarginGranularity", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::NV12, TestFormat::NV12, 1922, 1082, 16, kSubsampleYCbCr,
                            SubsampledMargin::ToGranularity);
}

// The same, one row and column past each picture.
TestCaseConfig TC053_Subsampled_YCbCr_NV12_MarginOne() {
    return createSubsampled("TC053_Subsampled_YCbCr_NV12_MarginOne", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::NV12, TestFormat::NV12, 1922, 1082, 16, kSubsampleYCbCr,
                            SubsampledMargin::OneRowAndColumn);
}

// The same, no margin: the rest of both images keeps its contents.
TestCaseConfig TC054_Subsampled_YCbCr_NV12_MarginNone() {
    return createSubsampled("TC054_Subsampled_YCbCr_NV12_MarginNone", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::NV12, TestFormat::NV12, 1922, 1082, 16, kSubsampleYCbCr,
                            SubsampledMargin::Unwritten);
}

// 10-bit, odd in both dimensions, a 64-sample granularity: 961x541 written to 1024x576.
TestCaseConfig TC055_Subsampled_YCbCr_P010_Odd_Margin64() {
    return createSubsampled("TC055_Subsampled_YCbCr_P010_Odd_Margin64", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::P010, TestFormat::P010, 1921, 1081, 64, kSubsampleYCbCr,
                            SubsampledMargin::ToGranularity);
}

// 12-bit: the mean rounds to a multiple of 16 in the 16-bit container.
TestCaseConfig TC056_Subsampled_YCbCr_P012() {
    return createSubsampled("TC056_Subsampled_YCbCr_P012", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::P012, TestFormat::P012, 1920, 1080, 2, kSubsampleYCbCr,
                            SubsampledMargin::Unwritten);
}

// Three planes; 258x130, the smallest picture for which H.264 and AV1 report downsampled
// pictures: 129x65.
TestCaseConfig TC057_Subsampled_YCbCr_I420_Floor() {
    return createSubsampled("TC057_Subsampled_YCbCr_I420_Floor", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::I420, TestFormat::I420, 258, 130, 2, kSubsampleYCbCr,
                            SubsampledMargin::OneRowAndColumn);
}

// 4:2:2: an invocation covers a 4x2 luma block; 683x384, odd in width.
TestCaseConfig TC058_Subsampled_YCbCr_NV16_OddHalfWidth() {
    return createSubsampled("TC058_Subsampled_YCbCr_NV16_OddHalfWidth", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::NV16, TestFormat::NV16, 1366, 768, 16, kSubsampleYCbCr,
                            SubsampledMargin::ToGranularity);
}

// 8K: 3840x2160.
TestCaseConfig TC059_Subsampled_YCbCr_NV12_8K() {
    return createSubsampled("TC059_Subsampled_YCbCr_NV12_8K", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::NV12, TestFormat::NV12, 7680, 4320, 2, kSubsampleYCbCr,
                            SubsampledMargin::Unwritten);
}

// 4:4:4: an invocation covers a 2x2 luma block; odd in both dimensions.
TestCaseConfig TC134_Subsampled_YCbCr_YUV444_Odd() {
    return createSubsampled("TC134_Subsampled_YCbCr_YUV444_Odd", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::YUV444, TestFormat::YUV444, 1921, 1081, 16, kSubsampleYCbCr,
                            SubsampledMargin::ToGranularity);
}

// 4:2:2, 10-bit, odd in both dimensions.
TestCaseConfig TC135_Subsampled_YCbCr_P210_Odd() {
    return createSubsampled("TC135_Subsampled_YCbCr_P210_Odd", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::P210, TestFormat::P210, 1365, 767, 16, kSubsampleYCbCr,
                            SubsampledMargin::OneRowAndColumn);
}

// RGBA input: the output's samples are converted values, which the subsampled picture
// takes as the output stores them.
TestCaseConfig TC136_Subsampled_YCbCr_RGBA_to_NV12_Odd() {
    return createSubsampled("TC136_Subsampled_YCbCr_RGBA_to_NV12_Odd", VulkanFilterYuvCompute::RGBA2YCBCR,
                            TestFormat::RGBA8, TestFormat::NV12, 1921, 1081, 32, kSubsampleYCbCr,
                            SubsampledMargin::ToGranularity);
}

TestCaseConfig TC137_Subsampled_YCbCr_RGBA_to_P010() {
    return createSubsampled("TC137_Subsampled_YCbCr_RGBA_to_P010", VulkanFilterYuvCompute::RGBA2YCBCR,
                            TestFormat::RGBA8, TestFormat::P010, 1920, 1080, 2, kSubsampleYCbCr,
                            SubsampledMargin::Unwritten);
}

// 4:4:4 to 4:2:0: the output's chroma is an average of the input's.
TestCaseConfig TC138_Subsampled_YCbCr_YUV444_to_NV12() {
    return createSubsampled("TC138_Subsampled_YCbCr_YUV444_to_NV12", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::YUV444, TestFormat::NV12, 1366, 768, 2, kSubsampleYCbCr,
                            SubsampledMargin::OneRowAndColumn);
}

// Three planes to two.
TestCaseConfig TC139_Subsampled_YCbCr_I420_to_NV12_Odd() {
    return createSubsampled("TC139_Subsampled_YCbCr_I420_to_NV12_Odd", VulkanFilterYuvCompute::YCBCRCOPY,
                            TestFormat::I420, TestFormat::NV12, 1922, 1082, 16, kSubsampleYCbCr,
                            SubsampledMargin::ToGranularity);
}

// Y only from RGBA input (the NVIDIA AQ map library with an RGBA source).
TestCaseConfig TC140_Subsampled_Y_RGBA_to_NV12() {
    return createSubsampled("TC140_Subsampled_Y_RGBA_to_NV12", VulkanFilterYuvCompute::RGBA2YCBCR,
                            TestFormat::RGBA8, TestFormat::NV12, 1920, 1080, 2, kSubsampleY,
                            SubsampledMargin::Unwritten);
}

// The luma of a Y'CbCr picture read alone through a single-plane view of its Y plane, as
// the NVIDIA AQ map library reads it in a session that encodes with the picture, against the
// Y-only output of the same filter.
static TestCaseConfig createLumaView(const char* name, VulkanFilterYuvCompute::FilterType filterType,
                                     TestFormat inFormat, TestFormat outFormat,
                                     uint32_t codedWidth, uint32_t codedHeight,
                                     uint32_t granularity, SubsampledMargin margin) {
    TestCaseConfig config = createSubsampled(name, filterType, inFormat, outFormat, codedWidth, codedHeight,
                                             granularity, kSubsampleYCbCr, margin);
    config.lumaViewTest = true;
    return config;
}

TestCaseConfig TC141_Subsampled_LumaView_NV12() {
    return createLumaView("TC141_Subsampled_LumaView_NV12", VulkanFilterYuvCompute::YCBCRCOPY,
                          TestFormat::NV12, TestFormat::NV12, 1920, 1080, 2, SubsampledMargin::Unwritten);
}

// Odd in both dimensions, the picture written up to a 16-sample granularity.
TestCaseConfig TC142_Subsampled_LumaView_NV12_Odd_Margin16() {
    return createLumaView("TC142_Subsampled_LumaView_NV12_Odd_Margin16", VulkanFilterYuvCompute::YCBCRCOPY,
                          TestFormat::NV12, TestFormat::NV12, 1921, 1081, 16, SubsampledMargin::ToGranularity);
}

// 10-bit: the luma image keeps the mean in quarter codes, the picture rounds it to codes.
TestCaseConfig TC143_Subsampled_LumaView_P010_Odd() {
    return createLumaView("TC143_Subsampled_LumaView_P010_Odd", VulkanFilterYuvCompute::YCBCRCOPY,
                          TestFormat::P010, TestFormat::P010, 1921, 1081, 16, SubsampledMargin::OneRowAndColumn);
}

// RGBA input: the main output's luma samples are converted values.
TestCaseConfig TC144_Subsampled_LumaView_RGBA_to_NV12() {
    return createLumaView("TC144_Subsampled_LumaView_RGBA_to_NV12", VulkanFilterYuvCompute::RGBA2YCBCR,
                          TestFormat::RGBA8, TestFormat::NV12, 1280, 720, 2, SubsampledMargin::Unwritten);
}

// Three planes to two, a 32-sample granularity.
TestCaseConfig TC145_Subsampled_LumaView_I420_to_NV12() {
    return createLumaView("TC145_Subsampled_LumaView_I420_to_NV12", VulkanFilterYuvCompute::YCBCRCOPY,
                          TestFormat::I420, TestFormat::NV12, 1366, 768, 32, SubsampledMargin::ToGranularity);
}

// =============================================================================
// YCbCr Clear Tests
// =============================================================================

TestCaseConfig TC050_YCbCrClear_NV12() {
    return createYCbCrClear("TC050_YCbCrClear_NV12", TestFormat::NV12);
}

TestCaseConfig TC051_YCbCrClear_P010() {
    return createYCbCrClear("TC051_YCbCrClear_P010", TestFormat::P010);
}

// =============================================================================
// YCbCr Format Conversion Tests (Different YCbCr in → out)
// =============================================================================

TestCaseConfig TC060_NV12_to_I420() {
    TestCaseConfig config;
    config.name = "TC060_NV12_to_I420";
    config.filterType = VulkanFilterYuvCompute::YCBCRCOPY;  // Format conversion uses copy path
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::I420,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC061_I420_to_NV12() {
    TestCaseConfig config;
    config.name = "TC061_I420_to_NV12";
    config.filterType = VulkanFilterYuvCompute::YCBCRCOPY;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::I420,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC062_NV12_to_NV16() {
    TestCaseConfig config;
    config.name = "TC062_NV12_to_NV16";
    config.filterType = VulkanFilterYuvCompute::YCBCRCOPY;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::NV16,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC063_NV12_to_YUV444() {
    TestCaseConfig config;
    config.name = "TC063_NV12_to_YUV444";
    config.filterType = VulkanFilterYuvCompute::YCBCRCOPY;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::YUV444,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC064_P010_to_NV12() {
    TestCaseConfig config;
    config.name = "TC064_P010_to_NV12";
    config.filterType = VulkanFilterYuvCompute::YCBCRCOPY;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::P010,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

// Additional P012 (12-bit 4:2:0) coverage. TC003_RGBA_to_P012 covers the RGBA->12-bit
// direction; these add the YCbCr<->YCbCr round trip (NV12->P012->NV12), so a 12-bit
// regression cannot hide behind the colour-conversion path. They run in the guarded
// harness, which refuses an unsupported format cleanly via isFormatSupported() rather than
// submitting work that hangs the GPU.
//
// Together with the 4:2:2 cases below they separate "12-bit is broken" from "one 12-bit
// format is broken": if these validate and a 12-bit 4:2:2 case does not, the fault is
// specific to that format and not to 12-bit support in general.
TestCaseConfig TC066_NV12_to_P012() {
    TestCaseConfig config;
    config.name = "TC066_NV12_to_P012";
    config.filterType = VulkanFilterYuvCompute::YCBCRCOPY;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;

    config.inputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::P012,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC067_P012_to_NV12() {
    TestCaseConfig config;
    config.name = "TC067_P012_to_NV12";
    config.filterType = VulkanFilterYuvCompute::YCBCRCOPY;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;

    config.inputs.push_back({
        .format = TestFormat::P012,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC068_RGBA_to_P012() {
    TestCaseConfig config;
    config.name = "TC068_RGBA_to_P012";
    config.filterType = VulkanFilterYuvCompute::RGBA2YCBCR;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;

    config.inputs.push_back({
        .format = TestFormat::RGBA8,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::P012,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC065_NV12_to_P010() {
    TestCaseConfig config;
    config.name = "TC065_NV12_to_P010";
    config.filterType = VulkanFilterYuvCompute::YCBCRCOPY;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::P010,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

// =============================================================================
// Buffer I/O Tests
// =============================================================================

TestCaseConfig TC070_RGBABuffer_to_NV12Image() {
    TestCaseConfig config;
    config.name = "TC070_RGBABuffer_to_NV12Image";
    config.filterType = VulkanFilterYuvCompute::RGBA2YCBCR;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::RGBA8,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC071_RGBAImage_to_NV12Buffer() {
    TestCaseConfig config;
    config.name = "TC071_RGBAImage_to_NV12Buffer";
    config.filterType = VulkanFilterYuvCompute::RGBA2YCBCR;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::RGBA8,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC072_RGBABuffer_to_NV12Buffer() {
    TestCaseConfig config;
    config.name = "TC072_RGBABuffer_to_NV12Buffer";
    config.filterType = VulkanFilterYuvCompute::RGBA2YCBCR;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::RGBA8,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC073_NV12Buffer_to_RGBAImage() {
    TestCaseConfig config;
    config.name = "TC073_NV12Buffer_to_RGBAImage";
    config.filterType = VulkanFilterYuvCompute::YCBCR2RGBA;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::RGBA8,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC074_NV12Image_to_RGBABuffer() {
    TestCaseConfig config;
    config.name = "TC074_NV12Image_to_RGBABuffer";
    config.filterType = VulkanFilterYuvCompute::YCBCR2RGBA;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::RGBA8,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC075_RGBABuffer_to_P010Buffer() {
    TestCaseConfig config;
    config.name = "TC075_RGBABuffer_to_P010Buffer";
    config.filterType = VulkanFilterYuvCompute::RGBA2YCBCR;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::RGBA8,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::P010,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC076_P010Buffer_to_RGBABuffer() {
    TestCaseConfig config;
    config.name = "TC076_P010Buffer_to_RGBABuffer";
    config.filterType = VulkanFilterYuvCompute::YCBCR2RGBA;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::P010,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::RGBA8,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC077_NV12Image_to_I420Buffer() {
    TestCaseConfig config;
    config.name = "TC077_NV12Image_to_I420Buffer";
    config.filterType = VulkanFilterYuvCompute::YCBCRCOPY;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;

    config.inputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::I420,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC078_I420Buffer_to_P010Buffer() {
    TestCaseConfig config;
    config.name = "TC078_I420Buffer_to_P010Buffer";
    config.filterType = VulkanFilterYuvCompute::YCBCRCOPY;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;

    config.inputs.push_back({
        .format = TestFormat::I420,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::P010,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

TestCaseConfig TC079_P010Buffer_to_NV12Image() {
    TestCaseConfig config;
    config.name = "TC079_P010Buffer_to_NV12Image";
    config.filterType = VulkanFilterYuvCompute::YCBCRCOPY;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;

    config.inputs.push_back({
        .format = TestFormat::P010,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    return config;
}

// =============================================================================
// Linear Tiling Tests
// =============================================================================

TestCaseConfig TC080_RGBA_to_NV12_Linear() {
    TestCaseConfig config = createRGBA2YCbCr("TC080_RGBA_to_NV12_Linear", TestFormat::NV12);
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

TestCaseConfig TC092_RGBA_to_NV12_Linear_LimitedRange() {
    TestCaseConfig config = createRGBA2YCbCr("TC092_RGBA_to_NV12_Linear_LimitedRange",
                                             TestFormat::NV12,
                                             VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                                             VK_SAMPLER_YCBCR_RANGE_ITU_NARROW);
    // Linear INPUT too: the optimal-tiled upload path is a documented TODO
    // (FilterTestApp.cpp), so an optimal RGBA input arrives as all-zero black
    // -- and black converts identically under every matrix, which is exactly
    // the case a colour-matrix test must not be.
    config.inputs[0].tiling = TilingMode::Linear;
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

TestCaseConfig TC096_RGBA_to_NV12_Linear_BT709_FullRange() {
    // The matched baseline for TC092/TC093/TC094: same linear input, same
    // linear output, BT.709 full range. Holding everything but one variable
    // is what makes those three decidable -- TC080 cannot serve, because its
    // optimal-tiled input arrives black.
    TestCaseConfig config = createRGBA2YCbCr("TC096_RGBA_to_NV12_Linear_BT709_FullRange",
                                             TestFormat::NV12,
                                             VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                                             VK_SAMPLER_YCBCR_RANGE_ITU_FULL);
    config.inputs[0].tiling = TilingMode::Linear;
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

TestCaseConfig TC093_RGBA_to_NV12_Linear_BT601() {
    TestCaseConfig config = createRGBA2YCbCr("TC093_RGBA_to_NV12_Linear_BT601",
                                             TestFormat::NV12,
                                             VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601,
                                             VK_SAMPLER_YCBCR_RANGE_ITU_FULL);
    config.inputs[0].tiling = TilingMode::Linear;
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

TestCaseConfig TC094_RGBA_to_NV12_Linear_BT2020() {
    TestCaseConfig config = createRGBA2YCbCr("TC094_RGBA_to_NV12_Linear_BT2020",
                                             TestFormat::NV12,
                                             VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020,
                                             VK_SAMPLER_YCBCR_RANGE_ITU_FULL);
    config.inputs[0].tiling = TilingMode::Linear;
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

TestCaseConfig TC095_RGBA_to_P010_Linear_LimitedRange() {
    TestCaseConfig config = createRGBA2YCbCr("TC095_RGBA_to_P010_Linear_LimitedRange",
                                             TestFormat::P010,
                                             VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                                             VK_SAMPLER_YCBCR_RANGE_ITU_NARROW);
    config.inputs[0].tiling = TilingMode::Linear;
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

TestCaseConfig TC081_RGBA_to_P010_Linear() {
    TestCaseConfig config = createRGBA2YCbCr("TC081_RGBA_to_P010_Linear", TestFormat::P010);
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

// The exact shape of the TRV repro that hangs the GPU: a 12-bit 4:2:2 compute-filter
// output in LINEAR tiling (TRV --postFilterFormat 14 --postFilterLinear 1). TC006b covers
// the same format in OPTIMAL tiling, so a linear-specific defect shows up as a difference
// between the two -- and here it is caught by isFormatSupported() instead of wedging the GPU.
TestCaseConfig TC084_RGBA_to_P212_Linear() {
    TestCaseConfig config = createRGBA2YCbCr("TC084_RGBA_to_P212_Linear", TestFormat::P212);
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

// Control: the 10-bit 4:2:2 twin, same linear tiling. P210 works in TRV, so this pins
// whether any difference is about 12-bit or about 4:2:2-in-linear generally.
TestCaseConfig TC085_RGBA_to_P210_Linear() {
    TestCaseConfig config = createRGBA2YCbCr("TC085_RGBA_to_P210_Linear", TestFormat::P210);
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

TestCaseConfig TC082_Linear_NV12_to_Optimal_NV12() {
    TestCaseConfig config = createYCbCrCopy("TC082_Linear_NV12_to_Optimal_NV12", TestFormat::NV12);
    config.inputs[0].tiling = TilingMode::Linear;
    config.outputs[0].tiling = TilingMode::Optimal;
    return config;
}

TestCaseConfig TC083_Optimal_NV12_to_Linear_NV12() {
    TestCaseConfig config = createYCbCrCopy("TC083_Optimal_NV12_to_Linear_NV12", TestFormat::NV12);
    config.inputs[0].tiling = TilingMode::Optimal;
    config.outputs[0].tiling = TilingMode::Linear;
    return config;
}

// =============================================================================
// Multi-Output Tests (Future - for flexible I/O)
// =============================================================================

TestCaseConfig TC090_Dual_Output_Optimal_Linear() {
    TestCaseConfig config;
    config.name = "TC090_Dual_Output_Optimal_Linear";
    config.filterType = VulkanFilterYuvCompute::RGBA2YCBCR;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::RGBA8,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    
    // Output 0: Optimal for encoder
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    
    // Output 1: Linear for dumper
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    
    return config;
}

TestCaseConfig TC091_Triple_Output_with_Subsampled() {
    TestCaseConfig config = TC090_Dual_Output_Optimal_Linear();
    config.name = "TC091_Triple_Output_with_Subsampled";
    config.filterFlags = VulkanFilterYuvCompute::FLAG_ENABLE_Y_SUBSAMPLING;
    
    // Output 2: 2x2 subsampled Y for AQ.
    // R8 is required here, not a multi-planar format: the filter binds this image's
    // combined view, and a multi-planar format gets a per-plane view of type
    // VK_IMAGE_VIEW_TYPE_2D_ARRAY while the generated shader declares subsampledImageY
    // as a plain image2D -- which is VUID-vkCmdDispatch-viewType-07752. R8_UNORM is
    // also what the real AQ path allocates for this target.
    config.outputs.push_back({
        .format = TestFormat::R8,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 960, .height = 540,  // Half resolution
        .generateTestPattern = false, .validateOutput = true
    });
    
    return config;
}

// =============================================================================
// Transfer Operation Tests (Pre/Post Transfer scenarios)
// =============================================================================

// Helper for transfer tests
static TestCaseConfig createTransferTest(const char* name, 
                                         TestFormat format,
                                         bool preTransfer,
                                         bool postTransfer,
                                         TilingMode srcTiling = TilingMode::Optimal,
                                         TilingMode dstTiling = TilingMode::Optimal,
                                         uint32_t width = 1920, uint32_t height = 1080) {
    TestCaseConfig config;
    config.name = name;
    config.filterType = VulkanFilterYuvCompute::YCBCRCOPY;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    // Enable pre/post transfer flags
    uint32_t flags = 0;
    if (preTransfer) {
        flags |= VulkanFilterYuvCompute::FLAG_PRE_TRANSFER;
    }
    if (postTransfer) {
        flags |= VulkanFilterYuvCompute::FLAG_POST_TRANSFER;
    }
    config.filterFlags = flags;
    
    config.inputs.push_back({
        .format = format,
        .resourceType = ResourceType::Image,
        .tiling = srcTiling,
        .width = width,
        .height = height,
        .generateTestPattern = true,
        .validateOutput = false
    });
    
    config.outputs.push_back({
        .format = format,
        .resourceType = ResourceType::Image,
        .tiling = dstTiling,
        .width = width,
        .height = height,
        .generateTestPattern = false,
        .validateOutput = true
    });
    
    return config;
}

// Pre-transfer: Linear source copied to optimal before compute
TestCaseConfig TC110_PreTransfer_LinearToOptimal_NV12() {
    return createTransferTest("TC110_PreTransfer_LinearToOptimal_NV12", 
                             TestFormat::NV12, true, false,
                             TilingMode::Linear, TilingMode::Optimal);
}

TestCaseConfig TC111_PreTransfer_LinearToOptimal_P010() {
    return createTransferTest("TC111_PreTransfer_LinearToOptimal_P010", 
                             TestFormat::P010, true, false,
                             TilingMode::Linear, TilingMode::Optimal);
}

// Post-transfer: Optimal output copied to linear after compute
TestCaseConfig TC112_PostTransfer_OptimalToLinear_NV12() {
    return createTransferTest("TC112_PostTransfer_OptimalToLinear_NV12", 
                             TestFormat::NV12, false, true,
                             TilingMode::Optimal, TilingMode::Linear);
}

TestCaseConfig TC113_PostTransfer_OptimalToLinear_P010() {
    return createTransferTest("TC113_PostTransfer_OptimalToLinear_P010", 
                             TestFormat::P010, false, true,
                             TilingMode::Optimal, TilingMode::Linear);
}

// Both pre and post transfer: Linear → Optimal → Compute → Optimal → Linear
TestCaseConfig TC114_PrePost_LinearOptimalLinear_NV12() {
    return createTransferTest("TC114_PrePost_LinearOptimalLinear_NV12", 
                             TestFormat::NV12, true, true,
                             TilingMode::Linear, TilingMode::Linear);
}

TestCaseConfig TC115_PrePost_LinearOptimalLinear_P010() {
    return createTransferTest("TC115_PrePost_LinearOptimalLinear_P010", 
                             TestFormat::P010, true, true,
                             TilingMode::Linear, TilingMode::Linear);
}

// Transfer with format conversion (RGBA input with post-transfer)
TestCaseConfig TC116_RGBA2NV12_PostTransfer_ToBuffer() {
    TestCaseConfig config;
    config.name = "TC116_RGBA2NV12_PostTransfer_ToBuffer";
    config.filterType = VulkanFilterYuvCompute::RGBA2YCBCR;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    config.filterFlags = VulkanFilterYuvCompute::FLAG_POST_TRANSFER;
    
    config.inputs.push_back({
        .format = TestFormat::RGBA8,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    
    // Primary output: optimal image
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    
    return config;
}

// Transfer-only operations (XFER filter types)
TestCaseConfig TC117_XFER_ImageToBuffer_NV12() {
    TestCaseConfig config;
    config.name = "TC117_XFER_ImageToBuffer_NV12";
    config.filterType = VulkanFilterYuvCompute::XFER_IMAGE_TO_BUFFER;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    
    return config;
}

TestCaseConfig TC118_XFER_BufferToImage_NV12() {
    TestCaseConfig config;
    config.name = "TC118_XFER_BufferToImage_NV12";
    config.filterType = VulkanFilterYuvCompute::XFER_BUFFER_TO_IMAGE;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Buffer,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    
    return config;
}

TestCaseConfig TC119_XFER_ImageToImage_LinearToOptimal() {
    TestCaseConfig config;
    config.name = "TC119_XFER_ImageToImage_LinearToOptimal";
    config.filterType = VulkanFilterYuvCompute::XFER_IMAGE_TO_IMAGE;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    
    return config;
}

TestCaseConfig TC120_XFER_ImageToImage_OptimalToLinear() {
    TestCaseConfig config;
    config.name = "TC120_XFER_ImageToImage_OptimalToLinear";
    config.filterType = VulkanFilterYuvCompute::XFER_IMAGE_TO_IMAGE;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    
    config.inputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Optimal,
        .width = 1920, .height = 1080,
        .generateTestPattern = true, .validateOutput = false
    });
    
    config.outputs.push_back({
        .format = TestFormat::NV12,
        .resourceType = ResourceType::Image,
        .tiling = TilingMode::Linear,
        .width = 1920, .height = 1080,
        .generateTestPattern = false, .validateOutput = true
    });
    
    return config;
}

// =============================================================================
// Edge Case Tests
// =============================================================================

TestCaseConfig TC100_Small_Resolution_64x64() {
    return createRGBA2YCbCr("TC100_Small_Resolution_64x64", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 64, 64);
}

// Resolution that is NOT a multiple of the workgroup or block size, which is what this
// case is for: it exercises the partial-workgroup bounds checks.
//
// The extent must still be even, because a 4:2:0 format cannot describe an odd dimension
// -- Vulkan requires even width and height for _420_
// (VUID-VkImageCreateInfo-format-04712/04713). 1922x1082 satisfies both constraints at
// once: legal for the format, and still not a multiple of 8 or 16.
TestCaseConfig TC101_Unaligned_Resolution_1922x1082() {
    return createRGBA2YCbCr("TC101_Unaligned_Resolution_1922x1082", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 1922, 1082);
}

TestCaseConfig TC102_4K_Resolution_3840x2160() {
    return createRGBA2YCbCr("TC102_4K_Resolution_3840x2160", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 3840, 2160);
}

TestCaseConfig TC103_8K_Resolution_7680x4320() {
    return createRGBA2YCbCr("TC103_8K_Resolution_7680x4320", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 7680, 4320);
}

TestCaseConfig TC104_Minimum_Resolution_2x2() {
    return createRGBA2YCbCr("TC104_Minimum_Resolution_2x2", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 2, 2);
}

// ODD extents, which no 4:2:0 case can carry: Vulkan requires each dimension to be a
// multiple of that axis's chroma subsampling, so an odd extent has to be carried by a
// format that does not subsample that axis. 4:4:4 subsamples neither, 4:2:2 subsamples
// width only, and between them the two cases below put an odd extent on both axes.
//
// An odd extent is the one shape in which the dispatch grid cannot be derived by
// halving: the last column and the last row are covered by a partial block and a
// partial workgroup, so a grid or a bounds check that rounds the wrong way drops them
// entirely rather than merely mis-sizing the work.
//
// SMALL ON PURPOSE. The verdict for these formats is a frame-average PSNR against a
// 30 dB threshold, and an average dilutes an edge: one dropped column out of 1921 is
// 40 dB and passes, while the same defect on 65 is 19 dB and fails. The extents are
// therefore the smallest that are still odd and still not a multiple of the workgroup
// or block size, so the edge is a large enough fraction of the frame for the gate to
// resolve it. Large unaligned extents are covered by the 4:2:0 case above.
TestCaseConfig TC105_Odd_Resolution_65x33_YUV444() {
    return createRGBA2YCbCr("TC105_Odd_Resolution_65x33_YUV444", TestFormat::YUV444,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 65, 33);
}

TestCaseConfig TC106_Odd_Height_66x33_NV16() {
    return createRGBA2YCbCr("TC106_Odd_Height_66x33_NV16", TestFormat::NV16,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 66, 33);
}

// =============================================================================
// RGBA/BGRA component-order tests
// =============================================================================
//
// WHAT THESE CASES ESTABLISH, and why colour bars cannot.
//
// The filter binds an RGBA input as one VK_DESCRIPTOR_TYPE_STORAGE_IMAGE and reads
// it with imageLoad(). GLSL offers exactly one 8-bit four-component storage format
// qualifier, `rgba8`, so a VK_FORMAT_B8G8R8A8_UNORM view is necessarily declared
// `rgba8`: the declaration cannot name the view's component order. The contract is
// that this does not matter -- component order is a property of the format, not of
// the access, so imageLoad() returns logical R,G,B,A for either format. BGRA8 is
// what a compositor most often produces, so that contract carries real traffic.
//
// All three cases stage THE SAME PICTURE -- four saturated quadrants: red, green,
// blue, white -- and are validated against ONE reference computed from the logical
// RGB values. A BGRA8 slot writes that picture the way its own format spells it,
// bytes 0 and 2 exchanged (TestIOSlot::bgraStageSwap):
//
//   TC130  RGBA8, bytes in the format's order  : must MATCH  (the baseline)
//   TC132  BGRA8, bytes in the format's order  : must MATCH  (the deliverable:
//                                                             component order
//                                                             resolved from the
//                                                             VkFormat)
//   TC133  BGRA8, bytes NOT exchanged          : must DIFFER (the control)
//
// WHY TC133 IS WHAT MAKES THE OTHER TWO MEAN ANYTHING. TC130 and TC132 both passing
// is also exactly what would be observed if the BGRA staging exchange never happened
// AND the VkFormat were ignored -- two errors cancelling. TC133 keeps the format and
// removes the exchange, so the picture in memory really is red/blue exchanged and the
// output MUST disagree with the reference.
//
// A red/blue exchange conserves the byte histogram exactly, so it is invisible to any
// checksum, size or histogram test of the image alone. Saturated primaries are what
// make it visible: red and blue sit at opposite ends of both chroma axes, so the error
// lands in Cb/Cr where the PSNR comparison reports it.

static TestCaseConfig createRgbaComponentOrderCase(const char* name,
                                                   TestFormat inputFormat,
                                                   bool expectMismatch) {
    // 256x256 rather than 1920x1080: the quadrant split lands on the 4:2:0 chroma
    // grid, so no chroma sample straddles a colour boundary and the expected chroma
    // is exact rather than a boundary average; and the frame is small enough to read
    // back and compare without dominating the suite's run time.
    TestCaseConfig config = createRGBA2YCbCr(name, TestFormat::NV12,
                                             VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                                             VK_SAMPLER_YCBCR_RANGE_ITU_FULL,
                                             256, 256);
    config.inputs[0].format  = inputFormat;
    config.inputs[0].pattern = TestPatternType::PurePrimaryQuadrants;
    config.expectReferenceMismatch = expectMismatch;
    return config;
}

TestCaseConfig TC130_RGBA_to_NV12_PurePrimaries_Storage() {
    return createRgbaComponentOrderCase("TC130_RGBA_to_NV12_PurePrimaries_Storage",
                                        TestFormat::RGBA8,
                                        /*expectMismatch*/ false);
}

TestCaseConfig TC132_BGRA_to_NV12_PurePrimaries_Storage() {
    // The required result is the YCbCr TC130 produces: the two cases are the same
    // picture, written the two ways the two formats spell it.
    return createRgbaComponentOrderCase("TC132_BGRA_to_NV12_PurePrimaries_Storage",
                                        TestFormat::BGRA8,
                                        /*expectMismatch*/ false);
}

TestCaseConfig TC133_BGRA_NoSwapControl_MustDiffer() {
    // THE CONTROL. A BGRA8 image deliberately loaded with UNEXCHANGED (logical
    // R,G,B,A) bytes. The picture in memory is therefore red/blue exchanged relative
    // to the reference, and a pipeline that honours the VkFormat must produce output
    // that DISAGREES with it. A pass here is what licenses reading TC130 and TC132 as
    // results rather than as a coincidence.
    TestCaseConfig config =
        createRgbaComponentOrderCase("TC133_BGRA_NoSwapControl_MustDiffer",
                                     TestFormat::BGRA8,
                                     /*expectMismatch*/ true);
    config.inputs[0].bgraStageSwap = false;
    return config;
}

// =============================================================================
// Test Set Getters
// =============================================================================

std::vector<TestCaseConfig> getAllStandardTests() {
    return {
        // RGBA to YCbCr
        TC001_RGBA_to_NV12(),
        TC001L_RGBA_to_NV12_Linear(),
        TC005L_RGBA_to_NV16_Linear(),
        TC007L_RGBA_to_YUV444_Linear(),
        TC031L_RGBA_to_NV12_LimitedRange_Linear(),
        TC034L_RGBA_to_YUV444_LimitedRange_Linear(),
        TC002_RGBA_to_P010(),
        TC003_RGBA_to_P012(),
        TC004_RGBA_to_I420(),
        TC005_RGBA_to_NV16(),
        TC006_RGBA_to_P210(),
        TC007_RGBA_to_YUV444(),
        TC008_RGBA_to_Y410(),

        // YCbCr to RGBA
        TC010_NV12_to_RGBA(),
        TC011_P010_to_RGBA(),
        TC012_P012_to_RGBA(),
        TC013_I420_to_RGBA(),
        TC014_NV16_to_RGBA(),
        TC015_P210_to_RGBA(),
        TC015b_P212_to_RGBA(),
        TC016_YUV444_to_RGBA(),
        TC017_Y410_to_RGBA(),
        TC018_NV12_to_RGBA_LimitedRange(),
        TC018b_P010_to_RGBA_LimitedRange(),
        TC018c_I420_to_RGBA_LimitedRange(),

        // Color primaries (BT.601, BT.709, BT.2020)
        TC020_RGBA_to_NV12_BT601(),
        TC021_RGBA_to_NV12_BT709(),
        TC022_RGBA_to_NV12_BT2020(),
        TC023_RGBA_to_P010_BT601(),
        TC024_RGBA_to_P010_BT709(),
        TC025_RGBA_to_P010_BT2020(),
        
        // Range (Full vs Limited)
        TC030_RGBA_to_NV12_FullRange(),
        TC031_RGBA_to_NV12_LimitedRange(),
        TC032_RGBA_to_P010_FullRange(),
        TC033_RGBA_to_P010_LimitedRange(),
        
        // YCbCr Copy
        TC040_YCbCrCopy_NV12(),
        TC041_YCbCrCopy_P010(),
        TC042_YCbCrCopy_I420(),
        TC043_YCbCrCopy_NV16(),
        TC044_YCbCrCopy_YUV444(),

        // 2x2 subsampled output
        TC045_Subsampled_Y_NV12(),
        TC046_Subsampled_Y_P010_Odd(),
        TC047_Subsampled_CbCr_NV12_OddHalf(),
        TC048_Subsampled_YCbCr_NV12(),
        TC049_Subsampled_YCbCr_NV12_2x2(),
        TC052_Subsampled_YCbCr_NV12_MarginGranularity(),
        TC053_Subsampled_YCbCr_NV12_MarginOne(),
        TC054_Subsampled_YCbCr_NV12_MarginNone(),
        TC055_Subsampled_YCbCr_P010_Odd_Margin64(),
        TC056_Subsampled_YCbCr_P012(),
        TC057_Subsampled_YCbCr_I420_Floor(),
        TC058_Subsampled_YCbCr_NV16_OddHalfWidth(),
        TC059_Subsampled_YCbCr_NV12_8K(),
        TC134_Subsampled_YCbCr_YUV444_Odd(),
        TC135_Subsampled_YCbCr_P210_Odd(),
        TC136_Subsampled_YCbCr_RGBA_to_NV12_Odd(),
        TC137_Subsampled_YCbCr_RGBA_to_P010(),
        TC138_Subsampled_YCbCr_YUV444_to_NV12(),
        TC139_Subsampled_YCbCr_I420_to_NV12_Odd(),
        TC140_Subsampled_Y_RGBA_to_NV12(),
        TC141_Subsampled_LumaView_NV12(),
        TC142_Subsampled_LumaView_NV12_Odd_Margin16(),
        TC143_Subsampled_LumaView_P010_Odd(),
        TC144_Subsampled_LumaView_RGBA_to_NV12(),
        TC145_Subsampled_LumaView_I420_to_NV12(),
        
        // YCbCr Clear
        TC050_YCbCrClear_NV12(),
        TC051_YCbCrClear_P010(),
        
        // YCbCr format conversion
        TC060_NV12_to_I420(),
        TC061_I420_to_NV12(),
        TC062_NV12_to_NV16(),
        TC063_NV12_to_YUV444(),
        TC064_P010_to_NV12(),
        TC065_NV12_to_P010(),
        TC006b_RGBA_to_P212(),
        TC084_RGBA_to_P212_Linear(),
        TC085_RGBA_to_P210_Linear(),
        TC066_NV12_to_P012(),
        TC067_P012_to_NV12(),
        TC068_RGBA_to_P012(),
        
        // Buffer I/O and transfer cases: getBufferIOTests() and getTransferTests().

        // Linear tiling
        TC080_RGBA_to_NV12_Linear(),
        TC081_RGBA_to_P010_Linear(),
        TC092_RGBA_to_NV12_Linear_LimitedRange(),
        TC093_RGBA_to_NV12_Linear_BT601(),
        TC094_RGBA_to_NV12_Linear_BT2020(),
        TC095_RGBA_to_P010_Linear_LimitedRange(),
        TC096_RGBA_to_NV12_Linear_BT709_FullRange(),
        TC082_Linear_NV12_to_Optimal_NV12(),
        TC083_Optimal_NV12_to_Linear_NV12(),
        
        // Multi-output: one filter invocation writes several destination images,
        // including a subsampled one. Both cases run and validate their output.
        TC090_Dual_Output_Optimal_Linear(),
        TC091_Triple_Output_with_Subsampled(),
        
        // Component order
        TC130_RGBA_to_NV12_PurePrimaries_Storage(),
        TC132_BGRA_to_NV12_PurePrimaries_Storage(),
        TC133_BGRA_NoSwapControl_MustDiffer(),

        // Edge cases
        TC100_Small_Resolution_64x64(),
        TC101_Unaligned_Resolution_1922x1082(),
        TC102_4K_Resolution_3840x2160(),
        TC103_8K_Resolution_7680x4320(),  // May exceed GPU memory
        TC104_Minimum_Resolution_2x2(),
        TC105_Odd_Resolution_65x33_YUV444(),
        TC106_Odd_Height_66x33_NV16(),
    };
}

std::vector<TestCaseConfig> getSmokeTests() {
    return {
        // One from each major category
        TC001_RGBA_to_NV12(),       // 8-bit 4:2:0
        // Linear on both sides: the ONLY case here whose pixels are actually checked.
        // Every optimal-tiled case below can neither upload its input nor read its output
        // back, so they verify submission, not conversion. Keep this one in the smoke set.
        TC001L_RGBA_to_NV12_Linear(),
        TC005L_RGBA_to_NV16_Linear(),
        TC007L_RGBA_to_YUV444_Linear(),
        TC031L_RGBA_to_NV12_LimitedRange_Linear(),
        TC034L_RGBA_to_YUV444_LimitedRange_Linear(),
        TC002_RGBA_to_P010(),       // 10-bit 4:2:0
        TC005_RGBA_to_NV16(),       // 8-bit 4:2:2
        TC007_RGBA_to_YUV444(),     // 8-bit 4:4:4
        TC010_NV12_to_RGBA(),       // YCbCr to RGBA
        TC040_YCbCrCopy_NV12(),     // Copy
        TC050_YCbCrClear_NV12(),    // Clear
        TC100_Small_Resolution_64x64(),   // Edge case
    };
}

std::vector<TestCaseConfig> getRGBA2YCbCrTests() {
    return {
        TC001_RGBA_to_NV12(),
        TC002_RGBA_to_P010(),
        TC003_RGBA_to_P012(),
        TC004_RGBA_to_I420(),
        TC005_RGBA_to_NV16(),
        TC006_RGBA_to_P210(),
        TC007_RGBA_to_YUV444(),
        TC008_RGBA_to_Y410(),
    };
}

std::vector<TestCaseConfig> getYCbCr2RGBATests() {
    return {
        TC010_NV12_to_RGBA(),
        TC011_P010_to_RGBA(),
        TC012_P012_to_RGBA(),
        TC013_I420_to_RGBA(),
        TC014_NV16_to_RGBA(),
        TC015_P210_to_RGBA(),
        TC016_YUV444_to_RGBA(),
        TC017_Y410_to_RGBA(),
        TC018_NV12_to_RGBA_LimitedRange(),
        TC018b_P010_to_RGBA_LimitedRange(),
        TC018c_I420_to_RGBA_LimitedRange(),
    };
}

std::vector<TestCaseConfig> get8BitTests() {
    return {
        TC001_RGBA_to_NV12(),
        TC004_RGBA_to_I420(),
        TC005_RGBA_to_NV16(),
        TC007_RGBA_to_YUV444(),
        TC010_NV12_to_RGBA(),
        TC013_I420_to_RGBA(),
        TC014_NV16_to_RGBA(),
        TC016_YUV444_to_RGBA(),
    };
}

std::vector<TestCaseConfig> get10BitTests() {
    return {
        TC002_RGBA_to_P010(),
        TC006_RGBA_to_P210(),
        TC008_RGBA_to_Y410(),
        TC011_P010_to_RGBA(),
        TC015_P210_to_RGBA(),
        TC017_Y410_to_RGBA(),
    };
}

std::vector<TestCaseConfig> get12BitTests() {
    return {
        TC003_RGBA_to_P012(),
        TC012_P012_to_RGBA(),
    };
}

std::vector<TestCaseConfig> getBufferIOTests() {
    // The filter's buffer input and output (FLAG_INPUT_BUFFER, FLAG_OUTPUT_BUFFER): an RGBA
    // buffer on the RGBA side, an NV12 or P010 buffer on the YCbCr side.
    return {
        TC070_RGBABuffer_to_NV12Image(),
        TC071_RGBAImage_to_NV12Buffer(),
        TC072_RGBABuffer_to_NV12Buffer(),
        TC073_NV12Buffer_to_RGBAImage(),
        TC074_NV12Image_to_RGBABuffer(),
        TC075_RGBABuffer_to_P010Buffer(),
        TC076_P010Buffer_to_RGBABuffer(),
        TC077_NV12Image_to_I420Buffer(),
        TC078_I420Buffer_to_P010Buffer(),
        TC079_P010Buffer_to_NV12Image(),
    };
}

std::vector<TestCaseConfig> getColorPrimariesTests() {
    return {
        TC020_RGBA_to_NV12_BT601(),
        TC021_RGBA_to_NV12_BT709(),
        TC022_RGBA_to_NV12_BT2020(),
        TC023_RGBA_to_P010_BT601(),
        TC024_RGBA_to_P010_BT709(),
        TC025_RGBA_to_P010_BT2020(),
    };
}

std::vector<TestCaseConfig> getTransferTests() {
    return {
        // Pre-transfer tests (linear → optimal before compute)
        TC110_PreTransfer_LinearToOptimal_NV12(),
        TC111_PreTransfer_LinearToOptimal_P010(),
        
        // Post-transfer tests (optimal → linear after compute)
        TC112_PostTransfer_OptimalToLinear_NV12(),
        TC113_PostTransfer_OptimalToLinear_P010(),
        
        // Combined pre+post transfer tests
        TC114_PrePost_LinearOptimalLinear_NV12(),
        TC115_PrePost_LinearOptimalLinear_P010(),
        
        // RGBA conversion with post-transfer
        TC116_RGBA2NV12_PostTransfer_ToBuffer(),

        // Transfer-only operations (XFER filter types)
        TC117_XFER_ImageToBuffer_NV12(),
        TC118_XFER_BufferToImage_NV12(),
        TC119_XFER_ImageToImage_LinearToOptimal(),
        TC120_XFER_ImageToImage_OptimalToLinear(),
    };
}

// =============================================================================
// FLAG_INPUT_SCALE cases: a source rectangle of the input scaled to the output
// =============================================================================
static TestCaseConfig createScaled(const char* name, VulkanFilterYuvCompute::FilterType filterType, TestFormat inputFormat,
                                   uint32_t inputWidth, uint32_t inputHeight, uint32_t offsetX, uint32_t offsetY, uint32_t rectWidth,
                                   uint32_t rectHeight, TestFormat outputFormat, uint32_t outputWidth, uint32_t outputHeight,
                                   TestPatternType pattern = TestPatternType::ColorBars) {
    TestCaseConfig config;
    config.name = name;
    config.filterType = filterType;
    config.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    config.filterFlags = VulkanFilterYuvCompute::FLAG_INPUT_SCALE;
    TestIOSlot input;
    input.format = inputFormat;
    input.width = inputWidth;
    input.height = inputHeight;
    input.codedWidth = rectWidth;
    input.codedHeight = rectHeight;
    input.codedOffsetX = offsetX;
    input.codedOffsetY = offsetY;
    input.pattern = pattern;
    input.generateTestPattern = true;
    input.validateOutput = false;
    config.inputs.push_back(input);
    TestIOSlot output;
    output.format = outputFormat;
    output.width = outputWidth;
    output.height = outputHeight;
    output.generateTestPattern = false;
    output.validateOutput = true;
    config.outputs.push_back(output);
    return config;
}

TestCaseConfig TC130_NV12_Downscale_1920x1080_to_1280x720() {
    return createScaled("TC130_NV12_Downscale_1920x1080_to_1280x720", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::NV12, 1920,
                        1080, 0, 0, 1920, 1080, TestFormat::NV12, 1280, 720);
}
TestCaseConfig TC131_NV12_CropUpscale_960x540_to_1920x1080() {
    return createScaled("TC131_NV12_CropUpscale_960x540_to_1920x1080", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::NV12, 1280,
                        720, 64, 32, 960, 540, TestFormat::NV12, 1920, 1080);
}
TestCaseConfig TC132_P010_to_NV12_Downscale() {
    return createScaled("TC132_P010_to_NV12_Downscale", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::P010, 1920, 1080, 0, 0,
                        1920, 1080, TestFormat::NV12, 960, 540);
}
TestCaseConfig TC133_NV12_to_P010_Upscale() {
    return createScaled("TC133_NV12_to_P010_Upscale", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::NV12, 640, 360, 0, 0, 640,
                        360, TestFormat::P010, 1920, 1080);
}
TestCaseConfig TC134_RGBA_to_NV12_CropDownscale() {
    return createScaled("TC134_RGBA_to_NV12_CropDownscale", VulkanFilterYuvCompute::RGBA2YCBCR, TestFormat::RGBA8, 1920, 1080, 100,
                        60, 1600, 900, TestFormat::NV12, 1280, 720);
}
TestCaseConfig TC135_NV12_Scale_SameSize() {
    return createScaled("TC135_NV12_Scale_SameSize", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::NV12, 1920, 1080, 0, 0, 1920,
                        1080, TestFormat::NV12, 1920, 1080);
}

// The cases below read 4:2:2 or 4:4:4, write it, convert a scaled Y'CbCr picture to RGBA, or change the bit depth in narrow
// range. Their input is random in every plane: a chroma sample read from a neighbouring row or column, or from the other
// chroma component, is far from the reference.
static TestCaseConfig createScaledRandom(const char* name, VulkanFilterYuvCompute::FilterType filterType, TestFormat inputFormat,
                                         uint32_t inputWidth, uint32_t inputHeight, uint32_t offsetX, uint32_t offsetY,
                                         uint32_t rectWidth, uint32_t rectHeight, TestFormat outputFormat, uint32_t outputWidth,
                                         uint32_t outputHeight) {
    return createScaled(name, filterType, inputFormat, inputWidth, inputHeight, offsetX, offsetY, rectWidth, rectHeight,
                        outputFormat, outputWidth, outputHeight, TestPatternType::Random);
}
static TestCaseConfig narrowRange(TestCaseConfig config) {
    config.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;
    return config;
}

TestCaseConfig TC150_P210_to_NV12_CropDownscale() {
    return createScaledRandom("TC150_P210_to_NV12_CropDownscale", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::P210, 1920, 1080,
                              64, 33, 1600, 901, TestFormat::NV12, 1280, 720);
}
TestCaseConfig TC151_NV24_to_NV12_Crop_SameSize() {
    return createScaledRandom("TC151_NV24_to_NV12_Crop_SameSize", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::NV24, 1280, 720,
                              31, 17, 960, 540, TestFormat::NV12, 960, 540);
}
TestCaseConfig TC152_NV12_to_P410_Upscale() {
    return createScaledRandom("TC152_NV12_to_P410_Upscale", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::NV12, 640, 360, 0, 0,
                              640, 360, TestFormat::P410, 1280, 720);
}
TestCaseConfig TC153_YUV444_to_NV16_Downscale() {
    return createScaledRandom("TC153_YUV444_to_NV16_Downscale", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::YUV444, 1920, 1080,
                              0, 0, 1920, 1080, TestFormat::NV16, 1280, 720);
}
TestCaseConfig TC154_RGBA_to_P410_Downscale_OddWidth() {
    return createScaledRandom("TC154_RGBA_to_P410_Downscale_OddWidth", VulkanFilterYuvCompute::RGBA2YCBCR, TestFormat::RGBA8, 1280,
                              720, 0, 0, 1280, 720, TestFormat::P410, 961, 540);
}
TestCaseConfig TC155_P210_to_RGBA_CropUpscale() {
    return createScaledRandom("TC155_P210_to_RGBA_CropUpscale", VulkanFilterYuvCompute::YCBCR2RGBA, TestFormat::P210, 640, 360, 2,
                              1, 638, 359, TestFormat::RGBA8, 1280, 720);
}
TestCaseConfig TC156_NV24_to_RGBA_Downscale_OddSize() {
    return createScaledRandom("TC156_NV24_to_RGBA_Downscale_OddSize", VulkanFilterYuvCompute::YCBCR2RGBA, TestFormat::NV24, 1280,
                              720, 0, 0, 1280, 720, TestFormat::RGBA8, 641, 361);
}
TestCaseConfig TC157_NV12_to_RGBA_Downscale() {
    return createScaledRandom("TC157_NV12_to_RGBA_Downscale", VulkanFilterYuvCompute::YCBCR2RGBA, TestFormat::NV12, 1920, 1080, 0,
                              0, 1920, 1080, TestFormat::RGBA8, 1280, 720);
}
TestCaseConfig TC158_P212_to_P012_Downscale() {
    return createScaledRandom("TC158_P212_to_P012_Downscale", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::P212, 1920, 1080, 0, 0,
                              1920, 1080, TestFormat::P012, 1280, 720);
}
TestCaseConfig TC159_P410_CropUpscale() {
    return createScaledRandom("TC159_P410_CropUpscale", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::P410, 1280, 720, 5, 3, 601,
                              401, TestFormat::P410, 1280, 720);
}
TestCaseConfig TC160_RGBA_to_P210_Upscale_OddHeight() {
    return createScaledRandom("TC160_RGBA_to_P210_Upscale_OddHeight", VulkanFilterYuvCompute::RGBA2YCBCR, TestFormat::RGBA8, 640,
                              360, 0, 0, 640, 360, TestFormat::P210, 960, 541);
}
TestCaseConfig TC161_NV16_to_NV12_CropDownscale() {
    return createScaledRandom("TC161_NV16_to_NV12_CropDownscale", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::NV16, 1920, 1080,
                              64, 33, 1600, 901, TestFormat::NV12, 1280, 720);
}
TestCaseConfig TC162_NV12_to_YUV444_CropUpscale_OddRect() {
    return createScaledRandom("TC162_NV12_to_YUV444_CropUpscale_OddRect", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::NV12, 1280,
                              720, 64, 32, 641, 361, TestFormat::YUV444, 1280, 720);
}
TestCaseConfig TC163_YUV444_to_RGBA_Downscale() {
    return createScaledRandom("TC163_YUV444_to_RGBA_Downscale", VulkanFilterYuvCompute::YCBCR2RGBA, TestFormat::YUV444, 1920, 1080,
                              0, 0, 1920, 1080, TestFormat::RGBA8, 1280, 720);
}
TestCaseConfig TC164_NV12_to_P010_Narrow_SameSize() {
    // Every 10-bit code is four times the 8-bit one.
    return narrowRange(createScaledRandom("TC164_NV12_to_P010_Narrow_SameSize", VulkanFilterYuvCompute::YCBCRCOPY,
                                          TestFormat::NV12, 1280, 720, 0, 0, 1280, 720, TestFormat::P010, 1280, 720));
}
TestCaseConfig TC165_P010_to_NV12_Narrow_Downscale() {
    return narrowRange(createScaledRandom("TC165_P010_to_NV12_Narrow_Downscale", VulkanFilterYuvCompute::YCBCRCOPY,
                                          TestFormat::P010, 1920, 1080, 0, 0, 1920, 1080, TestFormat::NV12, 1280, 720));
}
TestCaseConfig TC166_YUV444_to_P012_Narrow_Downscale() {
    return narrowRange(createScaledRandom("TC166_YUV444_to_P012_Narrow_Downscale", VulkanFilterYuvCompute::YCBCRCOPY,
                                          TestFormat::YUV444, 1280, 720, 0, 0, 1280, 720, TestFormat::P012, 960, 540));
}
TestCaseConfig TC167_P012_to_P010_Scale_SameSize() {
    return createScaledRandom("TC167_P012_to_P010_Scale_SameSize", VulkanFilterYuvCompute::YCBCRCOPY, TestFormat::P012, 1280, 720,
                              0, 0, 1280, 720, TestFormat::P010, 1280, 720);
}
TestCaseConfig TC168_RGBA_to_P010_Narrow_Upscale() {
    return narrowRange(createScaledRandom("TC168_RGBA_to_P010_Narrow_Upscale", VulkanFilterYuvCompute::RGBA2YCBCR,
                                          TestFormat::RGBA8, 640, 360, 0, 0, 640, 360, TestFormat::P010, 1280, 720));
}
TestCaseConfig TC169_P010_to_RGBA_Narrow_Downscale() {
    return narrowRange(createScaledRandom("TC169_P010_to_RGBA_Narrow_Downscale", VulkanFilterYuvCompute::YCBCR2RGBA,
                                          TestFormat::P010, 1280, 720, 0, 0, 1280, 720, TestFormat::RGBA8, 960, 540));
}
TestCaseConfig TC170_RGBA_to_Y410_Narrow_Downscale() {
    return narrowRange(createScaledRandom("TC170_RGBA_to_Y410_Narrow_Downscale", VulkanFilterYuvCompute::RGBA2YCBCR,
                                          TestFormat::RGBA8, 1280, 720, 0, 0, 1280, 720, TestFormat::Y410, 960, 540));
}

std::vector<TestCaseConfig> getScaleTests() {
    return {
        TC130_NV12_Downscale_1920x1080_to_1280x720(),
        TC131_NV12_CropUpscale_960x540_to_1920x1080(),
        TC132_P010_to_NV12_Downscale(),
        TC133_NV12_to_P010_Upscale(),
        TC134_RGBA_to_NV12_CropDownscale(),
        TC135_NV12_Scale_SameSize(),
        TC150_P210_to_NV12_CropDownscale(),
        TC151_NV24_to_NV12_Crop_SameSize(),
        TC152_NV12_to_P410_Upscale(),
        TC153_YUV444_to_NV16_Downscale(),
        TC154_RGBA_to_P410_Downscale_OddWidth(),
        TC155_P210_to_RGBA_CropUpscale(),
        TC156_NV24_to_RGBA_Downscale_OddSize(),
        TC157_NV12_to_RGBA_Downscale(),
        TC158_P212_to_P012_Downscale(),
        TC159_P410_CropUpscale(),
        TC160_RGBA_to_P210_Upscale_OddHeight(),
        TC161_NV16_to_NV12_CropDownscale(),
        TC162_NV12_to_YUV444_CropUpscale_OddRect(),
        TC163_YUV444_to_RGBA_Downscale(),
        TC164_NV12_to_P010_Narrow_SameSize(),
        TC165_P010_to_NV12_Narrow_Downscale(),
        TC166_YUV444_to_P012_Narrow_Downscale(),
        TC167_P012_to_P010_Scale_SameSize(),
        TC168_RGBA_to_P010_Narrow_Upscale(),
        TC169_P010_to_RGBA_Narrow_Downscale(),
        TC170_RGBA_to_Y410_Narrow_Downscale(),
    };
}

// =============================================================================
// Disabled cases
// =============================================================================

std::vector<DisabledTestCase> getDisabledTests() {
    // Each entry names the defect the case shows. A case leaves this list in the change
    // that fixes its defect.
    return {};
}

// =============================================================================
// Regression Tests (verifying bug fixes)
// =============================================================================

TestCaseConfig TC200_Regression_BT2020_NV12() {
    // Regression test for BT.2020 color primaries bug
    // Issue: BT.2020 was incorrectly mapped to BT.709 coefficients
    // Fixed in: pattern.cpp, VulkanFilterYuvCompute.cpp, ycbcr_utils.h
    return createRGBA2YCbCr("TC200_Regression_BT2020_NV12", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 1920, 1080);
}

TestCaseConfig TC201_Regression_BT2020_P010() {
    // Regression test for BT.2020 with 10-bit format
    return createRGBA2YCbCr("TC201_Regression_BT2020_P010", TestFormat::P010,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 1920, 1080);
}

TestCaseConfig TC202_Regression_BT2020_Limited() {
    // BT.2020 with limited range (HDR content use case)
    return createRGBA2YCbCr("TC202_Regression_BT2020_Limited", TestFormat::P010,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020,
                            VK_SAMPLER_YCBCR_RANGE_ITU_NARROW, 3840, 2160);
}

// =============================================================================
// Production Validation Tests
// =============================================================================

TestCaseConfig TC210_Production_HD_NV12_BT709() {
    // Standard HD production test: 1080p NV12 with BT.709
    return createRGBA2YCbCr("TC210_Production_HD_NV12_BT709", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 1920, 1080);
}

TestCaseConfig TC211_Production_HD_P010_BT709() {
    // HD 10-bit production test
    return createRGBA2YCbCr("TC211_Production_HD_P010_BT709", TestFormat::P010,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 1920, 1080);
}

TestCaseConfig TC212_Production_4K_NV12_BT2020() {
    // 4K HDR production test: 4K with BT.2020
    return createRGBA2YCbCr("TC212_Production_4K_NV12_BT2020", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 3840, 2160);
}

TestCaseConfig TC213_Production_4K_P010_BT2020() {
    // 4K HDR 10-bit production test
    return createRGBA2YCbCr("TC213_Production_4K_P010_BT2020", TestFormat::P010,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 3840, 2160);
}

TestCaseConfig TC214_Production_SD_NV12_BT601() {
    // SD production test: 480p with BT.601
    return createRGBA2YCbCr("TC214_Production_SD_NV12_BT601", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 720, 480);
}

TestCaseConfig TC215_Production_720p_NV12_BT709() {
    // 720p production test
    return createRGBA2YCbCr("TC215_Production_720p_NV12_BT709", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_FULL, 1280, 720);
}

// =============================================================================
// Broadcast Standard Tests (Limited Range)
// =============================================================================

TestCaseConfig TC220_Broadcast_HD_Limited() {
    // Broadcast HD: limited range for TV output
    return createRGBA2YCbCr("TC220_Broadcast_HD_Limited", TestFormat::NV12,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                            VK_SAMPLER_YCBCR_RANGE_ITU_NARROW, 1920, 1080);
}

TestCaseConfig TC221_Broadcast_4K_Limited() {
    // Broadcast 4K: limited range
    return createRGBA2YCbCr("TC221_Broadcast_4K_Limited", TestFormat::P010,
                            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020,
                            VK_SAMPLER_YCBCR_RANGE_ITU_NARROW, 3840, 2160);
}

// =============================================================================
// Get functions for new test categories
// =============================================================================

std::vector<TestCaseConfig> getRegressionTests() {
    return {
        TC200_Regression_BT2020_NV12(),
        TC201_Regression_BT2020_P010(),
        TC202_Regression_BT2020_Limited(),
    };
}

std::vector<TestCaseConfig> getProductionTests() {
    return {
        TC210_Production_HD_NV12_BT709(),
        TC211_Production_HD_P010_BT709(),
        TC212_Production_4K_NV12_BT2020(),
        TC213_Production_4K_P010_BT2020(),
        TC214_Production_SD_NV12_BT601(),
        TC215_Production_720p_NV12_BT709(),
        TC220_Broadcast_HD_Limited(),
        TC221_Broadcast_4K_Limited(),
    };
}

} // namespace TestCases
} // namespace vkfilter_test
