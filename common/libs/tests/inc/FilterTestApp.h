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

#ifndef _FILTER_TEST_APP_H_
#define _FILTER_TEST_APP_H_

#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <set>

#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkCodecUtils/VkImageResource.h"
#include "VkCodecUtils/VkBufferResource.h"
#include "VkCodecUtils/VulkanFilterYuvCompute.h"
#include "VkCodecUtils/VulkanCommandBufferPool.h"

// TestIOSlot::pattern is a TestPatternType, which this header therefore has to
// see rather than forward-declare (it is a scoped enum used by value).
#include "ColorConversion.h"

namespace vkfilter_test {

/**
 * @brief Supported test image/buffer formats
 * 
 * Value | Format  | Subsampling | Bit Depth | VkFormat
 * ------|---------|-------------|-----------|------------------------------------------
 * 0     | RGBA8   | N/A         | 8-bit     | VK_FORMAT_R8G8B8A8_UNORM
 * 1     | BGRA8   | N/A         | 8-bit     | VK_FORMAT_B8G8R8A8_UNORM
 * 2     | NV12    | 4:2:0       | 8-bit     | VK_FORMAT_G8_B8R8_2PLANE_420_UNORM
 * 3     | P010    | 4:2:0       | 10-bit    | VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16
 * 4     | P012    | 4:2:0       | 12-bit    | VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16
 * 5     | I420    | 4:2:0       | 8-bit     | VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM
 * 6     | NV16    | 4:2:2       | 8-bit     | VK_FORMAT_G8_B8R8_2PLANE_422_UNORM
 * 7     | P210    | 4:2:2       | 10-bit    | VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16
 * 8     | P212    | 4:2:2       | 12-bit    | VK_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16
 * 9     | YUV444  | 4:4:4       | 8-bit     | VK_FORMAT_G8_B8_R8_3PLANE_444_UNORM
 * 10    | NV24    | 4:4:4       | 8-bit     | VK_FORMAT_G8_B8R8_2PLANE_444_UNORM
 * 11    | P410    | 4:4:4       | 10-bit    | VK_FORMAT_G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16
 * 12    | Y410    | 4:4:4       | 10-bit    | VK_FORMAT_A2B10G10R10_UNORM_PACK32 (packed)
 * 13    | R8      | N/A         | 8-bit     | VK_FORMAT_R8_UNORM (luma alone)
 */
enum class TestFormat {
    // RGBA formats
    RGBA8,      // VK_FORMAT_R8G8B8A8_UNORM
    BGRA8,      // VK_FORMAT_B8G8R8A8_UNORM
    
    // 4:2:0 YCbCr formats
    NV12,       // VK_FORMAT_G8_B8R8_2PLANE_420_UNORM (8-bit, 2-plane)
    P010,       // VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 (10-bit, 2-plane)
    P012,       // VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16 (12-bit, 2-plane)
    I420,       // VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM (8-bit, 3-plane)
    
    // 4:2:2 YCbCr formats
    NV16,       // VK_FORMAT_G8_B8R8_2PLANE_422_UNORM (8-bit, 2-plane)
    P210,       // VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16 (10-bit, 2-plane)
    P212,       // VK_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16 (12-bit, 2-plane)
    
    // 4:4:4 YCbCr formats
    YUV444,     // VK_FORMAT_G8_B8_R8_3PLANE_444_UNORM (8-bit, 3-plane)
    NV24,       // VK_FORMAT_G8_B8R8_2PLANE_444_UNORM (8-bit, 2-plane)
    P410,       // VK_FORMAT_G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16 (10-bit, 2-plane)
    Y410,       // VK_FORMAT_A2B10G10R10_UNORM_PACK32 (10-bit, packed AVYU)

    // Single-plane luma. This is what the AQ path allocates for the subsampled-Y
    // target (VkVideoEncoder configures that pool as R8_UNORM), so a test that wants a
    // subsampled output names this format: a multi-planar format is bound through a
    // per-plane view, which is not what the subsampled binding declares.
    R8,         // VK_FORMAT_R8_UNORM (8-bit, single-plane)

    COUNT       // Number of formats
};

/**
 * @brief Convert TestFormat to VkFormat
 */
VkFormat toVkFormat(TestFormat format);

/**
 * @brief Get human-readable name for TestFormat
 */
const char* testFormatName(TestFormat format);

/**
 * @brief Resource type for test I/O
 */
enum class ResourceType {
    Image,      // VkImage (storage or sampled)
    Buffer,     // VkBuffer (storage buffer)
};

/**
 * @brief Image tiling mode
 */
enum class TilingMode {
    Optimal,    // VK_IMAGE_TILING_OPTIMAL
    Linear,     // VK_IMAGE_TILING_LINEAR
};

/**
 * @brief Test I/O slot configuration
 */
struct TestIOSlot {
    TestFormat      format{TestFormat::RGBA8};
    ResourceType    resourceType{ResourceType::Image};
    TilingMode      tiling{TilingMode::Optimal};
    uint32_t        width{1920};
    uint32_t        height{1080};

    /// The picture's coded extent inside the image, as a video picture resource
    /// carries it: the filter processes only this region, or writes an output up to it.
    /// 0 means the whole image. Read by the subsampled-output cases.
    uint32_t        codedWidth{0};
    uint32_t        codedHeight{0};
    /// FLAG_INPUT_SCALE cases, input slot: the source rectangle's offset in the image (even where
    /// the format subsamples chroma); its size is codedWidth x codedHeight.
    uint32_t        codedOffsetX{0};
    uint32_t        codedOffsetY{0};
    uint32_t codedW() const { return codedWidth  ? codedWidth  : width;  }
    uint32_t codedH() const { return codedHeight ? codedHeight : height; }
    
    /// Which pattern to fill an INPUT slot with: an RGBA picture, converted for a Y'CbCr
    /// format. NV16 and YUV444 inputs hold random bytes for the random pattern and a byte
    /// ramp for every other one.
    TestPatternType pattern{TestPatternType::ColorBars};

    /**
     * @brief BGRA8 slots only: write the pattern in B,G,R,A byte order (true,
     *        the default) or leave it in logical R,G,B,A order (false).
     *
     * THIS EXISTS TO BE SET FALSE ONCE, as the control that proves the BGRA
     * cases are testing anything at all.
     *
     * The BGRA cases stage byte-swapped pixels and validate against a
     * reference built from the logical colours, so they PASS when the pipeline
     * honours the VkFormat. But they would also pass if the swap never
     * happened AND the format were ignored -- two mistakes cancelling. Setting
     * this false breaks the symmetry deliberately: a BGRA image holding
     * unswapped RGBA bytes MUST come out red/blue-exchanged, so the case must
     * FAIL against the reference. If it passes, the format is not reaching the
     * GPU and every other BGRA result here is vacuous.
     */
    bool            bgraStageSwap{true};

    // For validation
    bool            generateTestPattern{true};  // Generate test pattern for inputs
    bool            validateOutput{true};       // Validate output against reference
};

/**
 * @brief Test case configuration
 */
struct TestCaseConfig {
    std::string                 name;
    VulkanFilterYuvCompute::FilterType filterType{VulkanFilterYuvCompute::RGBA2YCBCR};
    VkSamplerYcbcrModelConversion ycbcrModel{VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709};
    VkSamplerYcbcrRange         ycbcrRange{VK_SAMPLER_YCBCR_RANGE_ITU_FULL};
    
    std::vector<TestIOSlot>     inputs;
    std::vector<TestIOSlot>     outputs;
    
    float                       tolerance{0.02f};  // Validation tolerance (0.0-1.0)
    uint32_t                    filterFlags{0};    // VulkanFilterYuvCompute::FilterFlags

    /**
     * @brief The output is REQUIRED to disagree with the reference.
     *
     * Distinct from kKnownFilterDefects, which records a defect somebody
     * intends to fix. This records a property that is correct and permanent:
     * a configuration that CANNOT be right, asserted to be wrong so that the
     * claim is checked by the machine instead of resting in a comment.
     *
     * The case it exists for: a BGRA8 source whose bytes are staged in logical
     * R,G,B,A order rather than in the B,G,R,A order the format names (see
     * TestIOSlot::bgraStageSwap). The picture in memory is then red/blue
     * exchanged relative to the reference, so a pipeline that honours the
     * VkFormat cannot reproduce it. If that case ever MATCHES the reference,
     * the format is not reaching the GPU and every other component-order
     * result is vacuous -- which is exactly when a silent pass would be most
     * misleading.
     */
    bool                        expectReferenceMismatch{false};

    /**
     * @brief A case of the filter's 2x2 subsampled output (FilterTestApp::runSubsampledTest)
     *
     * inputs[0] is the picture (codedWidth/Height: its coded extent), outputs[0] the main
     * output (codedWidth/Height: the extent the filter writes, which may extend past the
     * input's coded extent to replicate its edges), outputs[1] the subsampled image
     * (codedWidth/Height: the extent the filter writes it to). filterFlags selects the
     * subsampled planes. With FLAG_ENABLE_CBCR_SUBSAMPLING the subsampled image has the
     * main output's format; with only FLAG_ENABLE_Y_SUBSAMPLING it is the single-plane
     * luma image of the NVIDIA AQ map library (R8 or R16 by the output's bit depth), and
     * outputs[1].format is not used.
     */
    bool                        subsampledOutputTest{false};

    /**
     * @brief A subsampledOutputTest case of a Y'CbCr picture whose luma is also read alone
     *
     * The luma plane of the subsampled picture is read through a single-plane view of the
     * plane (VkImageResourceView::CreatePlaneView), as the NVIDIA AQ map library reads it in a
     * session that encodes with the picture, and compared with the picture's plane and
     * with the Y-only output of the same filter (FilterTestApp::runSubsampledTest).
     */
    bool                        lumaViewTest{false};
};

/**
 * @brief Test result
 */
struct TestResult {
    std::string     testName;
    bool            passed{false};
    // Distinct from passed==false. A case is "unvalidated" when the harness could not
    // check its pixels at all (e.g. optimal-tiled resources, whose upload and readback
    // are not implemented), as opposed to having checked and found them wrong. Such
    // cases are their own category and must be reported separately for the test suite
    // to provide meaningful results.
    bool            unvalidated{false};
    std::string     errorMessage;
    double          psnrY{0.0};     // PSNR for Y plane (YCbCr) or R channel (RGBA)
    double          psnrCb{0.0};    // PSNR for Cb plane
    double          psnrCr{0.0};    // PSNR for Cr plane
    double          executionTimeMs{0.0};
};

/**
 * @brief Filter test application using VkCodecUtils infrastructure
 * 
 * This class provides a test framework for VulkanFilterYuvCompute
 * using only VkCodecUtils classes (no manual Vulkan allocations).
 */
class FilterTestApp {
public:
    FilterTestApp();
    ~FilterTestApp();
    
    /**
     * @brief Initialize Vulkan device and resources
     * @param verbose Enable verbose logging
     * @param descriptorBuffer Create the device with VK_EXT_descriptor_buffer and without
     *        VK_KHR_push_descriptor, so that the filter's descriptors go through descriptor buffers
     * @return VK_SUCCESS on success
     */
    VkResult init(bool verbose,
                  bool validate = false, const char* deviceUuidStr = nullptr,
                  bool descriptorBuffer = false);
    
    /**
     * @brief Run a single test case
     * @param config Test case configuration
     * @return Test result
     */
    TestResult runTest(const TestCaseConfig& config);
    
    /**
     * @brief Run all registered test cases
     * @return Vector of test results
     */
    std::vector<TestResult> runAllTests();
    
    /**
     * @brief Register a test case
     * @param config Test case configuration
     */
    void registerTest(const TestCaseConfig& config);
    
    /**
     * @brief Get list of registered test cases
     */
    const std::vector<TestCaseConfig>& getRegisteredTests() const { return m_testCases; }
    
    /**
     * @brief Print test results summary
     * @param results Test results to summarize
     */
    static void printSummary(const std::vector<TestResult>& results);
    
    /**
     * @brief Check if a format is supported for storage images
     */
    bool isFormatSupported(TestFormat format, ResourceType resourceType, TilingMode tiling) const;

private:
    // VkCodecUtils infrastructure
    VulkanDeviceContext                      m_vkDevCtx;
    
    // Registered test cases
    std::vector<TestCaseConfig>              m_testCases;
    
    // Command buffer pool for test execution
    VkCommandPool                            m_commandPool{VK_NULL_HANDLE};

    // Optimal-tiled images this run has host-uploaded a pattern into, via
    // uploadPatternToOptimalImage(). Those images are left in
    // VK_IMAGE_LAYOUT_GENERAL with their contents live, so runTest()'s
    // to-GENERAL barrier must name GENERAL as oldLayout for them -- naming
    // the create-info UNDEFINED would be legal and would DISCARD the pattern
    // that was just uploaded. Cleared per test: VkImage handles are
    // recycled once a test's resources are released, so a stale handle here
    // would alias an unrelated image in a later test.
    std::set<VkImage>                        m_hostUploadedOptimal;
    
    /**
     * @brief Create test input resource
     */
    VkResult createTestInput(const TestIOSlot& slot,
                            VkSharedBaseObj<VkImageResource>& outImage,
                            VkSharedBaseObj<VkImageResourceView>& outImageView,
                            VkSharedBaseObj<VkBufferResource>& outBuffer);
    
    /**
     * @brief Create test output resource
     */
    VkResult createTestOutput(const TestIOSlot& slot,
                             VkSharedBaseObj<VkImageResource>& outImage,
                             VkSharedBaseObj<VkImageResourceView>& outImageView,
                             VkSharedBaseObj<VkBufferResource>& outBuffer);
    
    /**
     * @brief Create a host-visible staging buffer
     *
     * @param size   Buffer size in bytes
     * @param usage  TRANSFER_SRC for upload staging, TRANSFER_DST for readback staging
     */
    VkResult createStagingBuffer(size_t size,
                                VkSharedBaseObj<VkBufferResource>& outBuffer,
                                VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    
    /**
     * @brief Generate a test pattern in an image or buffer.
     *
     * Both out-parameters describe the picture this call staged, never a second
     * independently generated one: a reference built from a regenerated pattern
     * silently tests nothing.
     *
     * @param pOutPatternData      Receives the bytes AS STAGED, which is what the
     *                             upload path copies into the resource.
     * @param pOutReferencePattern Receives the same picture in logical R,G,B,A order,
     *                             which is what the CPU reference generators expect.
     *                             The two differ only for a BGRA8 slot that stages its
     *                             bytes in the format's own order.
     */
    VkResult generateTestPattern(const TestIOSlot& slot,
                                VkSharedBaseObj<VkImageResource>& image,
                                VkSharedBaseObj<VkBufferResource>& buffer,
                                std::vector<uint8_t>* pOutPatternData = nullptr,
                                std::vector<uint8_t>* pOutReferencePattern = nullptr);
    
    /**
     * @brief Validate output against expected result
     */
    TestResult validateOutput(const TestCaseConfig& config,
                             const TestIOSlot& outputSlot,
                             VkSharedBaseObj<VkImageResource>& outputImage,
                             VkSharedBaseObj<VkBufferResource>& outputBuffer,
                             const std::vector<uint8_t>& referenceData,
                             const std::vector<uint8_t>& inputData);
    
    /**
     * @brief Read an OPTIMAL-tiled image back into a host-visible buffer.
     *
     * Takes the slot because the copy needs the format's plane geometry;
     * the image itself does not carry it in a form this harness can use.
     * The buffer comes back TIGHTLY PACKED -- plane after plane, no row
     * padding -- so it lines up with calculateImageSize() and with the CPU
     * reference without any further repacking.
     */
    VkResult copyImageToStagingBuffer(const TestIOSlot& slot,
                                     VkSharedBaseObj<VkImageResource>& image,
                                     VkSharedBaseObj<VkBufferResource>& stagingBuffer);

    /**
     * @brief Record the upload of a pattern into an image in the GENERAL layout.
     *
     * One region per plane, from a host-visible staging buffer that holds the planes
     * tightly packed, as generateTestPattern() stages them. The staging buffer must
     * outlive the submission. The caller records the barrier that orders the copy
     * before the image's next use.
     */
    VkResult recordPatternUpload(VkCommandBuffer cmdBuffer,
                                 const TestIOSlot& slot,
                                 VkSharedBaseObj<VkImageResource>& image,
                                 const std::vector<uint8_t>& pattern,
                                 VkSharedBaseObj<VkBufferResource>& stagingBuffer);

    /**
     * @brief Generate reference output data for validation
     */
    std::vector<uint8_t> generateReferenceOutput(const TestCaseConfig& config,
                                                 const std::vector<uint8_t>& inputData);
    
    /// One image of a subsampled-output case, by VkFormat (the luma image of the NVIDIA AQ
    /// map library has no TestFormat).
    struct RawImage {
        VkFormat                             format{VK_FORMAT_UNDEFINED};
        uint32_t                             width{0};
        uint32_t                             height{0};
        VkSharedBaseObj<VkImageResource>     image;
        VkSharedBaseObj<VkImageResourceView> view;
    };

    VkResult createRawImage(VkFormat format, uint32_t width, uint32_t height, RawImage& out);

    /**
     * @brief One dispatch of a filter with every output filled with a sentinel first
     *
     * Uploads |inBytes| (tightly packed planes) into |in|, fills |out| and |sub| (if
     * any) with kSubsampledTestSentinel, records the filter for the given coded extents,
     * and reads |out| and |sub| back tightly packed.
     */
    VkResult runFilterWithSentinel(VulkanFilterYuvCompute* filter,
                                   const RawImage& in, const std::vector<uint8_t>& inBytes,
                                   VkExtent2D inCoded,
                                   const RawImage& out, VkExtent2D outCoded,
                                   const RawImage* sub, VkExtent2D subCoded,
                                   std::vector<uint8_t>& outBytes,
                                   std::vector<uint8_t>* subBytes);

    /**
     * @brief Reads one plane of |image| through a single-plane storage view of it
     *
     * A compute dispatch loads every sample of the plane through
     * VkImageResourceView::CreatePlaneView's view of |planeAspect| (r8 or r16, as the NVIDIA
     * AQ map library declares its luma image) and stores it to a single-plane image of
     * |planeFormat|, which is read back tightly packed. |image| is in
     * VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, as runFilterWithSentinel leaves it.
     */
    VkResult readPlaneThroughView(const RawImage& image, VkImageAspectFlagBits planeAspect,
                                  VkFormat planeFormat, uint32_t planeWidth, uint32_t planeHeight,
                                  std::vector<uint8_t>& bytes);

    /**
     * @brief Runs a subsampledOutputTest case
     *
     * The filter runs twice on one pseudo-random picture: without the subsampled output,
     * and with it. The main outputs must be byte-identical (the subsampled output changes
     * nothing the filter writes to the main output, and the main output is written only up
     * to its coded extent rounded up to whole chroma samples). The subsampled output is
     * checked against a CPU model computed from the main output as read back: with
     * FLAG_ENABLE_CBCR_SUBSAMPLING the mean of the 2x2 main-output samples each sample
     * covers, clamped to the input's coded extent, rounded to a code of the format's bit
     * depth; with Y alone the mean of the 2x2 main-output luma samples (the NVIDIA
     * AQ map library). Every sample outside the extent each output is written to must keep
     * the sentinel.
     *
     * With lumaViewTest the picture's luma plane is also read through a single-plane view
     * (readPlaneThroughView) and must equal the plane byte for byte; and the filter runs a
     * third time with Y alone: the luma read through the view must be within one code of
     * the format's bit depth of the Y-only output wherever both are written, and, for an
     * 8-bit picture whose main-output luma samples are codes copied from the input, equal
     * to it wherever the mean of the four samples is not halfway between two codes.
     */
    TestResult runSubsampledTest(const TestCaseConfig& config);

    /**
     * @brief Calculate PSNR between two buffers
     */
    double calculatePSNR(const uint8_t* data1, const uint8_t* data2, size_t size);

    /**
     * @brief PSNR over 16-bit samples, for the 10/12-bit formats
     *
     * @param sizeBytes Byte count (halved internally to a sample count)
     */
    double calculatePSNR16(const uint8_t* data1, const uint8_t* data2, size_t sizeBytes);
};

/**
 * @brief Register standard test cases
 */
void registerStandardTestCases(FilterTestApp& app);

} // namespace vkfilter_test

#endif /* _FILTER_TEST_APP_H_ */
