#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include <cctype>
#include <filesystem>
#include <string>

// VK-1827: the Development editor (Vulkan validation on) crashed on the first NVIDIA Reflex sleep every time Frame
// Generation turned on (it forces Reflex on). The validation layer wraps every Vulkan handle (its unique_handles
// setting); Streamline 2.11's Reflex reached the driver below the layer (NvLowLatencyVk -> NVAPI), so the driver
// received the layer's wrapped low-latency semaphore (0x30000000003 in all three dumps) and dereferenced it.
// Streamline 2.14 (VK-1831) tries VK_NV_low_latency2 first, through the dispatch chain, but keeps NvLowLatencyVk as
// its fallback, so the guard stays.
// core::Device now turns the wrapping off when it enables the layer (VkLayerSettingsCreateInfoEXT chained, the
// extension not enabled: Streamline's instance proxy rejects layer-only extensions), and UpscaleManager turns Reflex
// and DLSS-G off when it could not. Device.cpp and UpscaleManager.cpp need Vulkan and the Streamline SDK, which Tests does not build
// against, so both are pinned as source text.

namespace
{
    namespace fs = std::filesystem;

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    size_t countOccurrences(const std::string& haystack, const std::string& needle)
    {
        size_t count = 0;
        for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size()))
            ++count;
        return count;
    }
}

TEST_SUITE("ReflexValidationHandles")
{
    TEST_CASE("Device::createInstance turns the validation layer's handle wrapping off when it enables the layer")
    {
        const std::string code = compactSource("VFEngine/graphics/core/Device.cpp");

        const size_t function = code.find("voidDevice::createInstance()");
        const size_t layersOn = code.find("createInfo.ppEnabledLayerNames=validationLayers.data();");
        const size_t settingsWay = code.find("createInfo.pNext=&layerSettings;");
        const size_t featuresWay = code.find("createInfo.pNext=&validationFeatures;");
        const size_t neitherWay = code.find("validationHandleWrapping=true;");
        const size_t extensionCount = code.find("createInfo.enabledExtensionCount=static_cast<uint32_t>(extensions.size());");
        const size_t create = code.find("instance=vk::createInstanceUnique(createInfo);");
        REQUIRE(function != std::string::npos);
        REQUIRE(layersOn != std::string::npos);
        REQUIRE(settingsWay != std::string::npos);
        REQUIRE(featuresWay != std::string::npos);
        REQUIRE(neitherWay != std::string::npos);
        REQUIRE(extensionCount != std::string::npos);
        REQUIRE(create != std::string::npos);

        // The setting and the fallback feature both say "no handle wrapping".
        CHECK(countOccurrences(code, "constvk::Bool32uniqueHandlesValue=VK_FALSE;") == 1);
        CHECK(countOccurrences(code, "constvk::LayerSettingEXTuniqueHandlesSetting{validationLayers[0],"
                                     "\"unique_handles\",vk::LayerSettingTypeEXT::eBool32,1,&uniqueHandlesValue};") == 1);
        CHECK(countOccurrences(code, "constvk::LayerSettingsCreateInfoEXTlayerSettings{1,&uniqueHandlesSetting};") == 1);
        CHECK(countOccurrences(code, "vk::ValidationFeatureDisableEXT::eUniqueHandles;") == 1);

        // Only the structure is chained, never the extension name: Streamline's vkCreateInstance proxy rejects an
        // instance extension that only a layer provides (VK_ERROR_EXTENSION_NOT_PRESENT; every validated instance,
        // the editor's and the GPU tests', failed to create when it was enabled).
        CHECK(code.find("push_back(VK_EXT_LAYER_SETTINGS_EXTENSION_NAME)") == std::string::npos);
        CHECK(code.find("push_back(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME)") == std::string::npos);

        // Inside createInstance, after the layer is enabled; the extension count is taken after the extension is
        // added, and all of it before the instance is created.
        CHECK(function < layersOn);
        CHECK(layersOn < settingsWay);
        CHECK(settingsWay < featuresWay);
        CHECK(featuresWay < neitherWay);
        CHECK(neitherWay < extensionCount);
        CHECK(extensionCount < create);
        CHECK(countOccurrences(code, "createInfo.enabledExtensionCount=static_cast<uint32_t>(extensions.size());") == 1);
    }

    TEST_CASE("UpscaleManager turns Reflex and DLSS-G off when the validation layer still wraps handles")
    {
        const std::string code = compactSource("VFEngine/graphics/render/upscaling/UpscaleManager.cpp");

        const size_t setDevice = code.find("boolUpscaleManager::setVulkanDevice(core::Device&device)");
        const size_t copyFlag = code.find("validationWrapsHandles=device.validationWrapsHandles();queryFeatureSupport();");
        const size_t query = code.find("voidUpscaleManager::queryFeatureSupport()");
        const size_t reflexQueried = code.find("reflexSupported=(reflexResult==sl::Result::eOk);");
        const size_t guard = code.find("if(validationWrapsHandles&&(reflexSupported||dlssGSupported)){"
                                       "reflexSupported=false;dlssGSupported=false;");
        REQUIRE(setDevice != std::string::npos);
        REQUIRE(copyFlag != std::string::npos);
        REQUIRE(query != std::string::npos);
        REQUIRE(reflexQueried != std::string::npos);
        REQUIRE(guard != std::string::npos);

        CHECK(setDevice < copyFlag);
        CHECK(query < reflexQueried);
        CHECK(reflexQueried < guard);
        CHECK(countOccurrences(code, "validationWrapsHandles=device.validationWrapsHandles();") == 1);
    }

    TEST_CASE("Device exposes whether the validation layer still wraps handles")
    {
        const std::string header = compactSource("VFEngine/graphics/core/Device.hpp");
        CHECK(countOccurrences(header, "boolvalidationHandleWrapping=false;") == 1);
        CHECK(countOccurrences(header, "boolvalidationWrapsHandles()const{returnvalidationHandleWrapping;}") == 1);
    }
}
