#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include <cctype>
#include <filesystem>
#include <string>

// VK-1831: Streamline 2.11.1 -> 2.14.16. 2.14 prefers VK_NV_low_latency2 for Vulkan Reflex, which runs through the
// Vulkan dispatch chain instead of NvLowLatencyVk -> NVAPI below the validation layer (VK-1827). Two engine changes
// come with it:
// - LL2's sleep mode belongs to the swapchain Streamline tracks (the last one created). Streamline sets it only from
//   slReflexSetOptions and never re-applies it when a swapchain is created, so the startup Off (sent before any
//   swapchain exists) and every mode after a recreate were lost: ReflexRequestGate drops a request identical to the
//   accepted one. SwapChain::init now calls UpscaleManager::onSwapchainCreated, which marks the gate and sends the
//   last requested settings again.
// - Streamline enables LL2 inside its vkCreateDevice proxy, and LL2 depends on VK_KHR_present_id or present_id2
//   (vk.xml), which nobody enabled (VUID-vkCreateDevice-ppEnabledExtensionNames-01387). Device::createLogicalDevice
//   enables VK_KHR_present_id when the device offers LL2 (present_id2 would need VK_KHR_get_surface_capabilities2).
// Device.cpp, SwapChain.cpp and UpscaleManager.cpp need Vulkan and the Streamline SDK, which Tests does not build
// against, so they are pinned as source text; the gate itself is tested in test_reflex_request_gate.cpp.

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

    // The text from `signature` to the next `next` (or to the end of the file).
    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& next)
    {
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(next, start + signature.size());
        return code.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }

    // The number a compacted `#define <name> <number>` holds, or -1 when the define is missing or holds no number.
    long long definedNumber(const std::string& code, const std::string& name)
    {
        const std::string needle = "#define" + name;
        const size_t at = code.find(needle);
        if (at == std::string::npos)
            return -1;
        size_t digits = at + needle.size();
        long long value = 0;
        bool any = false;
        while (digits < code.size() && std::isdigit(static_cast<unsigned char>(code[digits])) != 0)
        {
            value = value * 10 + (code[digits] - '0');
            any = true;
            ++digits;
        }
        return any ? value : -1;
    }

    std::string upscaleManagerSource()
    {
        return compactSource(fs::path("VFEngine") / "graphics" / "render" / "upscaling" / "UpscaleManager.cpp");
    }
}

TEST_SUITE("StreamlineUpgrade")
{
    TEST_CASE("the vendored Streamline SDK is 2.14.16")
    {
        const std::string header = compactSource(fs::path("dependencies") / "streamline" / "include" / "sl_version.h");
        CHECK(definedNumber(header, "SL_VERSION_MAJOR") == 2);
        CHECK(definedNumber(header, "SL_VERSION_MINOR") == 14);
        CHECK(definedNumber(header, "SL_VERSION_PATCH") == 16);
        CHECK(header.find("#defineSL_VERSION_MINOR14") != std::string::npos);
        CHECK(header.find("#defineSL_VERSION_PATCH16") != std::string::npos);
    }

    TEST_CASE("SwapChain::init re-sends the Reflex mode to every new swapchain, before anything else uses it")
    {
        const std::string code = compactSource(fs::path("VFEngine") / "graphics" / "core" / "SwapChain.cpp");
        const std::string init = bodyOf(code, "voidSwapChain::init(uint32_twidth,uint32_theight)", "voidSwapChain::cleanUp()");

        const size_t createdAt = init.find("createSwapchain(width,height);");
        const size_t resendAt =
            init.find("if(auto*upscaleManager=device.getUpscaleManager())upscaleManager->onSwapchainCreated();");
        const size_t viewsAt = init.find("createImageViews();");
        REQUIRE(createdAt != std::string::npos);
        REQUIRE(resendAt != std::string::npos);
        REQUIRE(viewsAt != std::string::npos);
        CHECK(createdAt < resendAt);
        CHECK(resendAt < viewsAt);

        CHECK(countOccurrences(code, "onSwapchainCreated()") == 1);
        CHECK(code.find("#include\"../render/upscaling/UpscaleManager.hpp\"") != std::string::npos);

        // Every recreate goes through init, so the re-send covers startup and every resize.
        const std::string recreate =
            bodyOf(code, "voidSwapChain::recreate(uint32_twidth,uint32_theight)", "voidSwapChain::createSwapchain(");
        CHECK(recreate.find("cleanUp();init(width,height);") != std::string::npos);
    }

    TEST_CASE("SwapChain::createSwapchain is the only place that creates a swapchain")
    {
        // Streamline's LL2 path tracks only the last swapchain created, and onSwapchainCreated runs only from
        // SwapChain::init: a second swapchain (an ImGui multi-viewport, another window) would take Reflex away from
        // the main one.
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());

        // Matches createSwapchainKHR, createSwapchainKHRUnique and vkCreateSwapchainKHR. Built from two literals so
        // this file, which the scan reads too, does not hold it.
        const std::string needle = std::string("reateSwapchain") + "KHR";
        size_t scanned = 0;
        size_t creations = 0;
        for (const char* folder : {"VFEngine", "plugins"})
        {
            REQUIRE(fs::exists(*root / folder));
            for (const auto& entry : fs::recursive_directory_iterator(*root / folder))
            {
                const fs::path extension = entry.path().extension();
                if (!entry.is_regular_file() ||
                    (extension != ".cpp" && extension != ".hpp" && extension != ".h" && extension != ".inl"))
                    continue;
                ++scanned;
                const std::string text = repo_scan::readFile(entry.path());
                if (text.find(needle) == std::string::npos)
                    continue;
                const size_t found = countOccurrences(repo_scan::stripComments(text), needle);
                if (found == 0)
                    continue;
                CAPTURE(entry.path().string());
                CHECK(entry.path().filename().string() == std::string("SwapChain.cpp"));
                creations += found;
            }
        }
        CHECK(scanned > 100u);
        CHECK(creations == 1u);
    }

    TEST_CASE("UpscaleManager::onSwapchainCreated marks the gate and sends the last requested settings")
    {
        const std::string code = upscaleManagerSource();

        const std::string body =
            bodyOf(code, "voidUpscaleManager::onSwapchainCreated()", "void*UpscaleManager::acquireFrameToken(");
        CHECK(body == "voidUpscaleManager::onSwapchainCreated(){#ifdefVF_STREAMLINE_ENABLED"
                      "if(!streamlineAvailable||!deviceSet||!reflexSupported)return;"
                      "reflexRequestGate.markSwapchainReplaced();"
                      "applyReflexSettings(requestedReflexSettings);#endif}");
        CHECK(countOccurrences(code, "markSwapchainReplaced()") == 1);

        // applyReflexSettings remembers what it was asked for first, before its unsupported early return, and
        // nothing else writes it.
        CHECK(countOccurrences(code, "requestedReflexSettings=settings;") == 1);
        CHECK(countOccurrences(code, "requestedReflexSettings=") == 1);
        const size_t function = code.find("voidUpscaleManager::applyReflexSettings(const::postprocess::ReflexSettings&settings)");
        REQUIRE(function != std::string::npos);
        CHECK(code.find("voidUpscaleManager::applyReflexSettings(const::postprocess::ReflexSettings&settings){"
                        "#ifdefVF_STREAMLINE_ENABLEDrequestedReflexSettings=settings;"
                        "if(!streamlineAvailable||!deviceSet||!reflexSupported){") == function);

        const std::string header =
            compactSource(fs::path("VFEngine") / "graphics" / "render" / "upscaling" / "UpscaleManager.hpp");
        CHECK(countOccurrences(header, "voidonSwapchainCreated();") == 1);
        CHECK(countOccurrences(header, "::postprocess::ReflexSettingsrequestedReflexSettings{};") == 1);
    }

    // VK-1819: Streamline reads its preferences only in slInit.
    TEST_CASE("UpscaleManager gives Streamline the log level and the log callback before slInit")
    {
        const std::string code = upscaleManagerSource();
        const size_t level = code.find("prefs.logLevel=toStreamlineLogLevel(launch::streamlineLogLevel());");
        const size_t callback = code.find("prefs.logMessageCallback=&onStreamlineLog;");
        const size_t init = code.find("slInit(prefs)");
        REQUIRE(level != std::string::npos);
        REQUIRE(callback != std::string::npos);
        REQUIRE(init != std::string::npos);
        CHECK(level < init);
        CHECK(callback < init);
        CHECK(countOccurrences(code, "slInit(") == 1);
        CHECK(countOccurrences(code, "prefs.logLevel=") == 1);
    }

    TEST_CASE("VK-1990: the device enables privateData for Streamline's private data slot")
    {
        const std::string code = compactSource(fs::path("VFEngine") / "graphics" / "core" / "Device.cpp");
        const std::string device =
            bodyOf(code, "voidDevice::createLogicalDevice()", "voidDevice::createStagingCommandPool()");

        const size_t features = device.find("vk::PhysicalDeviceVulkan13Featuresvulkan13Features{};");
        const size_t privateData = device.find("vulkan13Features.privateData=VK_TRUE;");
        const size_t create = device.find("logicalDevice=physicalDevice.createDeviceUnique(createInfo);");
        REQUIRE(features != std::string::npos);
        REQUIRE(privateData != std::string::npos);
        REQUIRE(create != std::string::npos);
        CHECK(features < privateData);
        CHECK(privateData < create);
        // Beside the Vulkan 1.3 struct this one is an error of its own (VUID-VkDeviceCreateInfo-pNext-06532).
        CHECK(code.find("PhysicalDevicePrivateDataFeatures") == std::string::npos);
    }

    TEST_CASE("Device::createLogicalDevice enables VK_KHR_present_id for Streamline's VK_NV_low_latency2")
    {
        const std::string code = compactSource(fs::path("VFEngine") / "graphics" / "core" / "Device.cpp");
        const std::string device =
            bodyOf(code, "voidDevice::createLogicalDevice()", "voidDevice::createStagingCommandPool()");

        const size_t streamlineAsked =
            device.find("autoslDeviceExtensions=render::upscaling::UpscaleManager::getRequiredDeviceExtensions();");
        const size_t streamlineAdded = device.find("activeDeviceExtensions.insert(activeDeviceExtensions.end(),"
                                                   "slDeviceExtensions.begin(),slDeviceExtensions.end());");
        const size_t offeredRead = device.find("constautooffered=physicalDevice.enumerateDeviceExtensionProperties();");
        const size_t budget = device.find("if(deviceOffers(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)){"
                                          "enableOnce(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);memoryBudgetSupported=true;}");
        const size_t lowLatency2 = device.find("if(window&&render::upscaling::UpscaleManager::isStreamlineAvailable()&&"
                                               "deviceOffers(VK_NV_LOW_LATENCY_2_EXTENSION_NAME))");
        const size_t presentId = device.find("if(deviceOffers(VK_KHR_PRESENT_ID_EXTENSION_NAME)){"
                                             "enableOnce(VK_KHR_PRESENT_ID_EXTENSION_NAME);}");
        const size_t count = device.find("createInfo.enabledExtensionCount=static_cast<uint32_t>(activeDeviceExtensions.size());");
        const size_t names = device.find("createInfo.ppEnabledExtensionNames=activeDeviceExtensions.data();");
        const size_t create = device.find("logicalDevice=physicalDevice.createDeviceUnique(createInfo);");
        REQUIRE(streamlineAsked != std::string::npos);
        REQUIRE(streamlineAdded != std::string::npos);
        REQUIRE(offeredRead != std::string::npos);
        REQUIRE(budget != std::string::npos);
        REQUIRE(lowLatency2 != std::string::npos);
        REQUIRE(presentId != std::string::npos);
        REQUIRE(count != std::string::npos);
        REQUIRE(names != std::string::npos);
        REQUIRE(create != std::string::npos);

        // Every extension is added before the count and the names are taken, and those before the device is created.
        CHECK(streamlineAsked < streamlineAdded);
        CHECK(streamlineAdded < offeredRead);
        CHECK(offeredRead < budget);
        CHECK(budget < lowLatency2);
        CHECK(lowLatency2 < presentId);
        CHECK(presentId < count);
        CHECK(count < names);
        CHECK(names < create);

        // The device's extensions are read once, and an extension already in the list is never added twice.
        CHECK(countOccurrences(device, "enumerateDeviceExtensionProperties(") == 1);
        CHECK(device.find("for(constchar*active:activeDeviceExtensions){if(strcmp(active,name)==0)return;}"
                          "activeDeviceExtensions.push_back(name);") != std::string::npos);
        CHECK(countOccurrences(device, "enableOnce(VK_KHR_PRESENT_ID_EXTENSION_NAME);") == 1);

        // present_id, never present_id2: the latter needs VK_KHR_get_surface_capabilities2, which nothing enables.
        CHECK(code.find("VK_KHR_PRESENT_ID_2") == std::string::npos);
        CHECK(code.find("VK_KHR_present_id2") == std::string::npos);
    }
}
