#include "MeshImporter.hpp"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <map>
#include <ranges>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace import::builtin
{
    namespace
    {
        constexpr unsigned char glbSig[] = {0x67, 0x6C, 0x54, 0x46};

        // VK-1642: a material texture that decodes as HDR is written as .vfHdr, not .vfImage, so the
        // written extension — not the fact that it came from the texture list — decides the asset
        // type. Registering a .vfHdr as Texture would put a BC6H payload behind the LDR texture path.
        // Compared lowercase against FileExtension::hdr ("vfHdr").
        bool isVfHdrPath(const std::string& path)
        {
            std::string ext = std::filesystem::path(path).extension().string();
            std::ranges::transform(ext, ext.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return ext == ".vfhdr";
        }

        bool matchesSignature(std::span<const unsigned char> header, std::span<const unsigned char> signature)
        {
            return header.size() >= signature.size() &&
                   std::equal(signature.begin(), signature.end(), header.begin());
        }

        bool isFBX(std::span<const unsigned char> header)
        {
            const std::string fbxSignature = "Kaydara FBX Binary";
            if (header.size() < fbxSignature.size()) return false;

            auto result = std::ranges::search(header, fbxSignature);
            return !result.empty();
        }

        bool isDAE(std::span<const unsigned char> header)
        {
            const std::string xmlStart = "<?xml";
            const std::string colladaRoot = "<COLLADA";

            if (header.size() < xmlStart.size()) return false;

            auto xmlResult = std::ranges::search(header, xmlStart);
            if (xmlResult.empty()) return false;

            auto colladaResult = std::ranges::search(header, colladaRoot);
            return !colladaResult.empty();
        }

        bool isGLTF(std::span<const unsigned char> header)
        {
            if (header.empty() || header[0] != '{') return false;

            const std::string gltfAsset = "\"asset\"";
            auto result = std::ranges::search(header, gltfAsset);
            return !result.empty();
        }

        bool isAnimationOnly(const pipeline::ImportContext& context)
        {
            const auto& options = context.file.config.customOptions;
            auto it = options.find("animationOnly");
            return it != options.end() && std::holds_alternative<bool>(it->second) &&
                   std::get<bool>(it->second);
        }

        bool isExtractEmbeddedTextures(const pipeline::ImportContext& context)
        {
            const auto& options = context.file.config.customOptions;
            auto it = options.find("extractEmbeddedTextures");
            return it != options.end() && std::holds_alternative<bool>(it->second) &&
                   std::get<bool>(it->second);
        }

        bool isCombineMeshes(const pipeline::ImportContext& context)
        {
            const auto& options = context.file.config.customOptions;
            auto it = options.find("combineMeshes");
            return it != options.end() && std::holds_alternative<bool>(it->second) &&
                   std::get<bool>(it->second);
        }

        bool isImportMaterialTextures(const pipeline::ImportContext& context)
        {
            const auto& options = context.file.config.customOptions;
            auto it = options.find("importMaterialTextures");
            return it != options.end() && std::holds_alternative<bool>(it->second) &&
                   std::get<bool>(it->second);
        }

        // ---- VK-1847: convex decomposition and fracture settings ----
        //
        // Declared options, so the .vfmeta records them and a reimport replays them. The option keys
        // are stored in sidecars: never rename one.

        template <typename T>
        struct Range
        {
            T min;
            T max;
        };

        constexpr Range<uint32_t> maxHullsRange{1, 64};
        constexpr Range<uint32_t> maxVerticesPerHullRange{8, 256}; // Jolt's limit is 256
        constexpr Range<uint32_t> resolutionRange{10000, 500000};
        constexpr Range<float> minVolumeErrorRange{0.1f, 10.0f};
        constexpr Range<uint32_t> recursionDepthRange{4, 16};
        constexpr Range<uint32_t> fragmentCountRange{2, 100};
        constexpr Range<float> innerUVScaleRange{0.1f, 10.0f};
        constexpr Range<uint32_t> clusterCountRange{1, 20};
        constexpr Range<float> clusterRadiusRange{0.01f, 1.0f};

        using OptionValues = std::map<std::string, importConfig::ImportOptionValue>;

        // Each resolve* takes the option when it is set (with the right type), else the value the
        // caller put into the struct, and stores the value actually used back into the options.
        void resolveBool(OptionValues& options, const char* key, bool& value)
        {
            const auto it = options.find(key);
            if (it != options.end() && std::holds_alternative<bool>(it->second))
                value = std::get<bool>(it->second);
            options[key] = value;
        }

        void resolveUInt(OptionValues& options, const char* key, uint32_t& value, Range<uint32_t> range)
        {
            int64_t resolved = value;
            const auto it = options.find(key);
            if (it != options.end() && std::holds_alternative<int32_t>(it->second))
                resolved = std::get<int32_t>(it->second);
            value = static_cast<uint32_t>(std::clamp<int64_t>(resolved, range.min, range.max));
            options[key] = static_cast<int32_t>(value);
        }

        // Every 32-bit pattern is a valid seed; the option channel holds it as int32_t.
        void resolveSeed(OptionValues& options, const char* key, uint32_t& value)
        {
            const auto it = options.find(key);
            if (it != options.end() && std::holds_alternative<int32_t>(it->second))
                value = static_cast<uint32_t>(std::get<int32_t>(it->second));
            options[key] = static_cast<int32_t>(value);
        }

        void resolveFloat(OptionValues& options, const char* key, float& value, Range<float> range)
        {
            const auto it = options.find(key);
            if (it != options.end())
            {
                if (std::holds_alternative<float>(it->second))
                    value = std::get<float>(it->second);
                else if (std::holds_alternative<int32_t>(it->second)) // a hand-written "1" in JSON
                    value = static_cast<float>(std::get<int32_t>(it->second));
            }
            value = std::clamp(value, range.min, range.max);
            options[key] = value;
        }

        template <typename TEnum>
        void resolveEnum(OptionValues& options, const char* key, TEnum& value, TEnum last)
        {
            uint32_t index = static_cast<uint32_t>(value);
            resolveUInt(options, key, index, {0, static_cast<uint32_t>(last)});
            value = static_cast<TEnum>(index);
        }

        void resolveMeshOptions(importConfig::ImportConfig& config)
        {
            auto& options = config.customOptions;

            auto& mesh = config.meshConfig;
            resolveBool(options, "generateConvexDecomposition", mesh.generateConvexDecomposition);
            resolveEnum(options, "vhacdPreset", mesh.vhacdPreset, importConfig::VHACDPreset::Custom);
            resolveUInt(options, "vhacdMaxHulls", mesh.maxConvexHulls, maxHullsRange);
            resolveUInt(options, "vhacdMaxVerticesPerHull", mesh.maxVerticesPerHull, maxVerticesPerHullRange);
            resolveUInt(options, "vhacdResolution", mesh.vhacdResolution, resolutionRange);
            resolveFloat(options, "vhacdMinVolumeError", mesh.minVolumePercentError, minVolumeErrorRange);
            resolveUInt(options, "vhacdMaxRecursionDepth", mesh.maxRecursionDepth, recursionDepthRange);
            resolveBool(options, "vhacdShrinkWrap", mesh.shrinkWrap);

            auto& fracture = mesh.fractureConfig;
            resolveBool(options, "generateFractureData", fracture.generateFractureData);
            resolveUInt(options, "fractureFragmentCount", fracture.fragmentCount, fragmentCountRange);
            resolveEnum(options, "fractureSeedDistribution", fracture.seedDistribution,
                        importConfig::FractureSeedDistribution::Clustered);
            resolveSeed(options, "fractureRandomSeed", fracture.randomSeed);
            resolveFloat(options, "fractureInnerUVScale", fracture.innerUVScale, innerUVScaleRange);
            resolveBool(options, "fractureConvexHulls", fracture.generateConvexHulls);
            resolveUInt(options, "fractureClusterCount", fracture.clusterCount, clusterCountRange);
            resolveFloat(options, "fractureClusterRadius", fracture.clusterRadius, clusterRadiusRange);
        }

        ImportOptionDesc boolOption(std::string key, std::string label, std::string tooltip, bool defaultValue)
        {
            ImportOptionDesc desc;
            desc.key = std::move(key);
            desc.label = std::move(label);
            desc.tooltip = std::move(tooltip);
            desc.type = ImportOptionDesc::Type::Bool;
            desc.defaultValue = defaultValue;
            return desc;
        }

        ImportOptionDesc intOption(std::string key, std::string label, std::string tooltip,
                                   uint32_t defaultValue, Range<uint32_t> range)
        {
            ImportOptionDesc desc;
            desc.key = std::move(key);
            desc.label = std::move(label);
            desc.tooltip = std::move(tooltip);
            desc.type = ImportOptionDesc::Type::Int;
            desc.defaultValue = static_cast<int32_t>(defaultValue);
            desc.minValue = static_cast<float>(range.min);
            desc.maxValue = static_cast<float>(range.max);
            return desc;
        }

        ImportOptionDesc floatOption(std::string key, std::string label, std::string tooltip,
                                     float defaultValue, Range<float> range)
        {
            ImportOptionDesc desc;
            desc.key = std::move(key);
            desc.label = std::move(label);
            desc.tooltip = std::move(tooltip);
            desc.type = ImportOptionDesc::Type::Float;
            desc.defaultValue = defaultValue;
            desc.minValue = range.min;
            desc.maxValue = range.max;
            return desc;
        }

        ImportOptionDesc enumOption(std::string key, std::string label, std::string tooltip,
                                    int32_t defaultValue, std::vector<std::string> names)
        {
            ImportOptionDesc desc;
            desc.key = std::move(key);
            desc.label = std::move(label);
            desc.tooltip = std::move(tooltip);
            desc.type = ImportOptionDesc::Type::Enum;
            desc.defaultValue = defaultValue;
            desc.enumNames = std::move(names);
            return desc;
        }

        void appendMeshOptions(std::vector<ImportOptionDesc>& options)
        {
            const importConfig::MeshImportConfig mesh; // the engine's defaults
            options.push_back(boolOption("generateConvexDecomposition", "Generate Convex Decomposition",
                "Split the mesh into convex hulls for physics colliders", mesh.generateConvexDecomposition));
            options.push_back(enumOption("vhacdPreset", "Quality Preset",
                "Fast: prototyping. Balanced: recommended. Quality: most accurate, slower. "
                "Custom: set every parameter yourself",
                static_cast<int32_t>(mesh.vhacdPreset), {"Fast", "Balanced", "Quality", "Custom"}));
            options.push_back(intOption("vhacdMaxHulls", "Max Hulls",
                "Maximum number of convex hulls to generate", mesh.maxConvexHulls, maxHullsRange));
            options.push_back(intOption("vhacdMaxVerticesPerHull", "Max Vertices Per Hull",
                "Maximum vertices per hull (Jolt Physics limit: 256)", mesh.maxVerticesPerHull,
                maxVerticesPerHullRange));
            options.push_back(intOption("vhacdResolution", "Resolution",
                "Voxel resolution. Higher = more accurate but slower", mesh.vhacdResolution, resolutionRange));
            options.push_back(floatOption("vhacdMinVolumeError", "Min Volume Error %",
                "Stop subdividing when a hull is within this % of the mesh volume", mesh.minVolumePercentError,
                minVolumeErrorRange));
            options.push_back(intOption("vhacdMaxRecursionDepth", "Max Recursion Depth",
                "Maximum recursion depth for hull splitting", mesh.maxRecursionDepth, recursionDepthRange));
            options.push_back(boolOption("vhacdShrinkWrap", "Shrink Wrap",
                "Snap hull vertices to the original mesh surface", mesh.shrinkWrap));

            const auto& fracture = mesh.fractureConfig;
            options.push_back(boolOption("generateFractureData", "Generate Fracture Data",
                "Also write <name>_fractured.vfMesh, the pre-broken version a Destructible uses",
                fracture.generateFractureData));
            options.push_back(intOption("fractureFragmentCount", "Fragment Count",
                "How many pieces to aim for", fracture.fragmentCount, fragmentCountRange));
            options.push_back(enumOption("fractureSeedDistribution", "Seed Distribution",
                "Uniform: pieces of similar size. Clustered: small pieces around a few points",
                static_cast<int32_t>(fracture.seedDistribution), {"Uniform", "Clustered"}));
            // min == max: any value
            options.push_back(intOption("fractureRandomSeed", "Random Seed",
                "The same seed and settings always give the same pieces", fracture.randomSeed, {0, 0}));
            options.push_back(floatOption("fractureInnerUVScale", "Inner UV Scale",
                "Texture scale on the broken surfaces", fracture.innerUVScale, innerUVScaleRange));
            options.push_back(boolOption("fractureConvexHulls", "Generate Convex Hulls Per Fragment",
                "Give every piece its own convex collider", fracture.generateConvexHulls));
            options.push_back(intOption("fractureClusterCount", "Cluster Count",
                "Number of points the pieces gather around", fracture.clusterCount, clusterCountRange));
            options.push_back(floatOption("fractureClusterRadius", "Cluster Radius",
                "Size of each cluster", fracture.clusterRadius, clusterRadiusRange));
        }

        bool isOBJ(std::span<const unsigned char> header)
        {
            const std::vector<std::string> objKeywords = {"# ", "v ", "vn ", "vt ", "f ", "o ", "g "};

            std::string headerStr(header.begin(), header.end());

            for (const auto& keyword : objKeywords)
            {
                if (headerStr.find(keyword) != std::string::npos)
                {
                    return true;
                }
            }

            return false;
        }
    }

    std::vector<FormatInfo> MeshImporter::formats() const
    {
        return {
            {"GLB", "Model Files", {"glb"}, FileExtension::mesh, resource::AssetType::Mesh, 100},
            {"FBX", "Model Files", {"fbx"}, FileExtension::mesh, resource::AssetType::Mesh, 50},
            {"DAE", "Model Files", {"dae"}, FileExtension::mesh, resource::AssetType::Mesh, 40},
            {"GLTF", "Model Files", {"gltf"}, FileExtension::mesh, resource::AssetType::Mesh, 30},
            {"OBJ", "Model Files", {"obj"}, FileExtension::mesh, resource::AssetType::Mesh, 20},
        };
    }

    bool MeshImporter::matches(const std::string& fileType, const DetectionInput& input) const
    {
        if (fileType == "GLB") return matchesSignature(input.header, glbSig);
        if (fileType == "FBX") return isFBX(input.header);
        if (fileType == "DAE") return isDAE(input.header);
        if (fileType == "GLTF") return isGLTF(input.header);
        if (fileType == "OBJ") return isOBJ(input.header);
        return false;
    }

    void MeshImporter::process(pipeline::ImportContext& context)
    {
        // Before anything reads meshConfig; the sidecar is written from context.file.config later.
        resolveMeshOptions(context.file.config);

        const bool animationOnly = isAnimationOnly(context);

        if (!animationOnly)
        {
            // Mesh extraction reports 0-70% of the file, animation extraction 70-100%.
            types::MeshProgressCallback meshProgress = nullptr;
            if (context.progressCallback)
            {
                meshProgress = [&context](float progress)
                {
                    context.progressCallback(context.fileName, context.fileIndex + 1,
                                             context.totalFiles, progress * 0.7f);
                };
            }

            // Split layout writes one .vfMesh per Assimp mesh. Combined static
            // layout writes one multi-submesh .vfMesh. Surface every produced
            // file so the controller creates the matching metadata and result.
            // Optionally (VK-55), embedded textures are extracted to .vfImage.
            const bool extractEmbedded = isExtractEmbeddedTextures(context);
            const bool importMaterialTextures = isImportMaterialTextures(context);

            std::vector<std::string> writtenMeshes;
            std::vector<std::string> writtenTextures;
            const auto outputLayout = isCombineMeshes(context)
                                          ? types::MeshOutputLayout::CombinedStatic
                                          : types::MeshOutputLayout::Split;
            meshProcessor.loadFromFile(context.file, context.fileName, context.location, outputLayout, meshProgress,
                                       &writtenMeshes,
                                       (extractEmbedded || importMaterialTextures) ? &writtenTextures : nullptr);

            for (auto& path : writtenMeshes)
                context.outputFiles.push_back({std::move(path), resource::AssetType::Mesh});

            for (auto& path : writtenTextures)
            {
                const resource::AssetType type = isVfHdrPath(path) ? resource::AssetType::HDR
                                                                   : resource::AssetType::Texture;
                context.outputFiles.push_back({std::move(path), type});
            }
        }

        types::AnimationProgressCallback animProgress = nullptr;
        if (context.progressCallback)
        {
            const float base = animationOnly ? 0.0f : 0.7f;
            const float span = animationOnly ? 1.0f : 0.3f;
            animProgress = [&context, base, span](float progress)
            {
                context.progressCallback(context.fileName, context.fileIndex + 1,
                                         context.totalFiles, base + progress * span);
            };
        }

        // One <file>_<take>.vfAnim per animation; each gets its own result and .vfmeta.
        std::vector<std::string> writtenClips;
        animationProcessor.loadFromFile(context.file, context.fileName, context.location, animProgress,
                                        &writtenClips);

        // Nothing else is produced in animation-only mode, so no clip is a failed import
        // (FileProcessingStage turns the exception into a failed result).
        if (animationOnly && writtenClips.empty())
            throw std::runtime_error("animation-only import wrote no .vfAnim: '" + context.file.path +
                                     "' has no animations or could not be read");

        for (auto& path : writtenClips)
            context.outputFiles.push_back({std::move(path), resource::AssetType::Animation});

        if (context.outputFiles.empty())
            throw std::runtime_error("'" + context.file.path + "' contains no meshes or animations");
    }

    std::vector<ImportOptionDesc> MeshImporter::options() const
    {
        ImportOptionDesc animationOnly;
        animationOnly.key = "animationOnly";
        animationOnly.label = "Animation Only";
        animationOnly.tooltip = "Extract only animations (.vfAnim) and skip the mesh data entirely";
        animationOnly.type = ImportOptionDesc::Type::Bool;
        animationOnly.defaultValue = false;

        ImportOptionDesc extractEmbeddedTextures;
        extractEmbeddedTextures.key = "extractEmbeddedTextures";
        extractEmbeddedTextures.label = "Extract Embedded Textures";
        extractEmbeddedTextures.tooltip =
            "Extract textures embedded in the model file and save each as a separate .vfImage asset";
        extractEmbeddedTextures.type = ImportOptionDesc::Type::Bool;
        extractEmbeddedTextures.defaultValue = false;

        ImportOptionDesc combineMeshes;
        combineMeshes.key = "combineMeshes";
        combineMeshes.label = "Combine Meshes";
        combineMeshes.tooltip =
            "Write one multi-submesh .vfMesh for static models so one Mesh Component renders the complete model";
        combineMeshes.type = ImportOptionDesc::Type::Bool;
        combineMeshes.defaultValue = false;

        ImportOptionDesc importMaterialTextures;
        importMaterialTextures.key = "importMaterialTextures";
        importMaterialTextures.label = "Import Textures";
        importMaterialTextures.tooltip =
            "Import the textures referenced by the model's materials as .vfImage assets (external files "
            "resolved next to the model, or embedded). Materials are not created automatically.";
        importMaterialTextures.type = ImportOptionDesc::Type::Bool;
        importMaterialTextures.defaultValue = false;

        std::vector<ImportOptionDesc> result = {animationOnly, extractEmbeddedTextures, combineMeshes,
                                                importMaterialTextures};
        appendMeshOptions(result);
        return result;
    }
}
