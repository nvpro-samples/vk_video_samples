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

/**
 * @file main.cpp
 * @brief VulkanFilterYuvCompute Test Application
 * 
 * This test application validates the VulkanFilterYuvCompute filter
 * with various input/output format combinations.
 * 
 * Usage:
 *   vk_filter_test [options]
 * 
 * Options:
 *   --help, -h       Show this help message
 *   --verbose, -v    Enable verbose output
 *   --smoke          Run only smoke tests (quick validation)
 *   --all            Run every set but the disabled cases
 *   --test <name>    Run one case by name, a disabled one included
 *   --list           List every set, and the disabled cases with their defects
 *   --descriptor-buffer  Bind the filter's descriptors through descriptor buffers
 */

#include <iostream>
#include <string>
#include <vector>
#include <cstring>

#include "VkCodecUtils/VulkanDeviceContext.h"
#include "FilterTestApp.h"
#include "TestCases.h"

using namespace vkfilter_test;

void printUsage(const char* programName) {
    std::cout << "VulkanFilterYuvCompute Test Application\n" << std::endl;
    std::cout << "Usage: " << programName << " [options]\n" << std::endl;
    std::cout << "Options:" << std::endl;
    std::cout << "  --help, -h       Show this help message" << std::endl;
    std::cout << "  --verbose, -v    Enable verbose output" << std::endl;
    std::cout << "  --validate       Enable Vulkan validation layers; any error fails the run" << std::endl;
    std::cout << "  --smoke          Run only smoke tests (quick validation)" << std::endl;
    std::cout << "  --all            Run the standard, regression, production, buffer I/O and" << std::endl;
    std::cout << "                   transfer tests (every set but the disabled cases)" << std::endl;
    std::cout << "  --production     Run production validation tests" << std::endl;
    std::cout << "  --regression     Run regression tests (verify bug fixes)" << std::endl;
    std::cout << "  --primaries      Run color primaries tests (BT.601/709/2020)" << std::endl;
    std::cout << "  --test <name>    Run one case by name, a disabled one included" << std::endl;
    std::cout << "  --list           List every set, and the disabled cases with their defects" << std::endl;
    std::cout << "  --descriptor-buffer  Bind the filter's descriptors through descriptor buffers" << std::endl;
    std::cout << "                       (VK_EXT_descriptor_buffer) instead of push descriptors" << std::endl;
    std::cout << "  --deviceUuid <uuid>  Select the GPU by UUID (see vulkaninfo), not by index." << std::endl;
    std::cout << "                       Without it the first enumerated device wins, which on a" << std::endl;
    std::cout << "                       multi-GPU box is rarely the one under test." << std::endl;
    std::cout << std::endl;
}

void listTests() {
    std::cout << "Available Tests:\n" << std::endl;
    
    std::cout << "=== SMOKE TESTS ===" << std::endl;
    auto smokeTests = TestCases::getSmokeTests();
    for (const auto& test : smokeTests) {
        std::cout << "  " << test.name << std::endl;
    }
    
    std::cout << "\n=== REGRESSION TESTS ===" << std::endl;
    auto regressionTests = TestCases::getRegressionTests();
    for (const auto& test : regressionTests) {
        std::cout << "  " << test.name << std::endl;
    }
    
    std::cout << "\n=== PRODUCTION TESTS ===" << std::endl;
    auto productionTests = TestCases::getProductionTests();
    for (const auto& test : productionTests) {
        std::cout << "  " << test.name << std::endl;
    }
    
    std::cout << "\n=== COLOR PRIMARIES TESTS ===" << std::endl;
    auto primariesTests = TestCases::getColorPrimariesTests();
    for (const auto& test : primariesTests) {
        std::cout << "  " << test.name << std::endl;
    }
    
    std::cout << "\n=== ALL STANDARD TESTS ===" << std::endl;
    auto allTests = TestCases::getAllStandardTests();
    for (const auto& test : allTests) {
        std::cout << "  " << test.name << std::endl;
    }

    std::cout << "\n=== BUFFER I/O TESTS ===" << std::endl;
    auto bufferIOTests = TestCases::getBufferIOTests();
    for (const auto& test : bufferIOTests) {
        std::cout << "  " << test.name << std::endl;
    }

    std::cout << "\n=== TRANSFER TESTS ===" << std::endl;
    auto transferTests = TestCases::getTransferTests();
    for (const auto& test : transferTests) {
        std::cout << "  " << test.name << std::endl;
    }

    std::cout << "\n=== SCALE TESTS ===" << std::endl;
    for (const auto& test : TestCases::getScaleTests()) {
        std::cout << "  " << test.name << std::endl;
    }

    // No set runs these; --test runs one by name. Each line is the case and its defect.
    std::cout << "\n=== DISABLED TESTS ===" << std::endl;
    auto disabledTests = TestCases::getDisabledTests();
    for (const auto& disabled : disabledTests) {
        std::cout << "  " << disabled.config.name << ": " << disabled.defect << std::endl;
    }
    
    std::cout << std::endl;
}

// Every case a set runs: what --all runs and what --test searches first. The smoke
// and primaries sets are subsets of the standard set.
static std::vector<TestCaseConfig> getAllRunnableTests() {
    std::vector<TestCaseConfig> tests = TestCases::getAllStandardTests();
    for (auto getSet : {TestCases::getRegressionTests, TestCases::getProductionTests,
                        TestCases::getBufferIOTests, TestCases::getTransferTests, TestCases::getScaleTests}) {
        auto set = getSet();
        tests.insert(tests.end(), set.begin(), set.end());
    }
    return tests;
}


// ---------------------------------------------------------------------------
// CTest skip semantics.
//
// A host with no usable Vulkan device has proved nothing about this test's
// subject, so it must report SKIPPED (CTest's conventional 77), not a pass and
// not a failure. Only device-AVAILABILITY results map to 77. Every other
// VkResult -- VK_ERROR_DEVICE_LOST, VK_ERROR_OUT_OF_*_MEMORY, anything else --
// stays a hard exit 1, so a real regression inside init() cannot hide behind
// this arm and get itself reported as "skipped".
// ---------------------------------------------------------------------------
static const int kCTestSkipExitCode = 77;

static bool IsNoUsableDeviceResult(VkResult result) {
    switch (result) {
        case VK_ERROR_INCOMPATIBLE_DRIVER:    // -9: no ICD the loader can use
        case VK_ERROR_INITIALIZATION_FAILED:  // -3: loader/ICD refused to come up
        case VK_ERROR_EXTENSION_NOT_PRESENT:  // -7: no device offers what we need
        case VK_ERROR_LAYER_NOT_PRESENT:      // -6
        case VK_ERROR_FEATURE_NOT_PRESENT:    // -8: device lacks a required feature
            return true;
        default:
            return false;
    }
}

int main(int argc, char* argv[]) {
    bool verbose = false;
    bool validate = false;
    bool runAll = false;
    bool runProduction = false;
    bool runRegression = false;
    bool runPrimaries = false;
    std::string specificTest;
    std::string deviceUuid;
    bool descriptorBuffer = false;

    // Parse command-line arguments
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printUsage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            verbose = true;
        } else if (strcmp(argv[i], "--validate") == 0) {
            // Validation WITHOUT the verbose log firehose, so the gate is usable in
            // CI: the layers are on, and any ERROR-severity message that survives the
            // suppressed-id list fails the run at exit.
            validate = true;
        } else if (strcmp(argv[i], "--smoke") == 0) {
            runAll = false;
        } else if (strcmp(argv[i], "--all") == 0) {
            runAll = true;
        } else if (strcmp(argv[i], "--production") == 0) {
            runProduction = true;
        } else if (strcmp(argv[i], "--regression") == 0) {
            runRegression = true;
        } else if (strcmp(argv[i], "--primaries") == 0) {
            runPrimaries = true;
        } else if (strcmp(argv[i], "--test") == 0 && i + 1 < argc) {
            specificTest = argv[++i];
            runAll = false;
        } else if (strcmp(argv[i], "--descriptor-buffer") == 0) {
            descriptorBuffer = true;
        } else if (strcmp(argv[i], "--deviceUuid") == 0 && i + 1 < argc) {
            deviceUuid = argv[++i];
        } else if (strcmp(argv[i], "--list") == 0) {
            listTests();
            return 0;
        } else {
            std::cerr << "Unknown option: " << argv[i] << std::endl;
            printUsage(argv[0]);
            return 1;
        }
    }
    
    std::cout << "========================================" << std::endl;
    std::cout << "VulkanFilterYuvCompute Test Application" << std::endl;
    std::cout << "========================================\n" << std::endl;
    
    // Create test application
    FilterTestApp app;
    
    // Initialize Vulkan
    VkResult result = app.init(verbose, validate, deviceUuid.empty() ? nullptr : deviceUuid.c_str(),
                               descriptorBuffer);
    if (result != VK_SUCCESS) {
        std::cerr << "Failed to initialize test application: " << result << std::endl;
        if (IsNoUsableDeviceResult(result)) {
            std::cerr << "No usable Vulkan device on this host: reporting SKIPPED ("
                      << kCTestSkipExitCode << "). Nothing was proved either way."
                      << std::endl;
            return kCTestSkipExitCode;
        }
        return 1;
    }
    
    // Register test cases
    std::vector<TestCaseConfig> testsToRun;
    
    if (!specificTest.empty()) {
        // Find the case in the sets, then among the disabled cases: running a disabled
        // case by name is how its defect is reproduced.
        bool found = false;
        for (const auto& test : getAllRunnableTests()) {
            if (test.name == specificTest) {
                testsToRun.push_back(test);
                found = true;
                break;
            }
        }
        if (!found) {
            for (const auto& disabled : TestCases::getDisabledTests()) {
                if (disabled.config.name == specificTest) {
                    std::cout << "[DISABLED] " << specificTest << ": " << disabled.defect
                              << " (running it because --test named it)" << std::endl;
                    testsToRun.push_back(disabled.config);
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            std::cerr << "Test not found: " << specificTest << std::endl;
            std::cerr << "Use --list to see available tests." << std::endl;
            return 1;
        }
    } else if (runAll) {
        testsToRun = getAllRunnableTests();
    } else if (runProduction) {
        testsToRun = TestCases::getProductionTests();
    } else if (runRegression) {
        testsToRun = TestCases::getRegressionTests();
    } else if (runPrimaries) {
        testsToRun = TestCases::getColorPrimariesTests();
    } else {
        testsToRun = TestCases::getSmokeTests();
    }
    
    // Register tests
    for (const auto& test : testsToRun) {
        app.registerTest(test);
    }
    
    // Run tests
    auto results = app.runAllTests();
    
    // Count real failures. A case the harness could not check at all (optimal-tiled
    // resources, no CPU reference model) is reported separately and does not fail the
    // run -- but a run in which NOTHING was validated does, because a suite that
    // validates nothing must not exit zero.
    int failures = 0;
    int validated = 0;
    for (const auto& result : results) {
        if (result.passed) {
            validated++;
        } else if (!result.unvalidated) {
            failures++;
        }
    }

    if ((failures == 0) && (validated == 0) && !results.empty()) {
        fprintf(stderr, "vk_filter_test: no case validated its output; refusing to "
                        "report success.\n");
        return 1;
    }

    // A validation error is a failure, not a log line: a suite that only prints VUIDs
    // is not a gate, so a nonzero count fails the run even when every case passed its
    // own checks.
    const uint32_t vErrors = VulkanDeviceContext::GetValidationErrorCount();
    if (vErrors != 0) {
        fprintf(stderr, "vk_filter_test: %u Vulkan validation error(s) during the run; "
                        "failing.\n", vErrors);
        return 1;
    }
    if (validate) {
        fprintf(stdout, "vk_filter_test: validation layers enabled, 0 errors.\n");
    }

    return failures > 0 ? 1 : 0;
}
