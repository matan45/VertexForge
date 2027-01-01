#include "HLODSource.hpp"
#include "SectorRepartitionPlanner.hpp"
#include "../math/TransformUtils.hpp"
#include "../print/Log.hpp"
#include "../serialization/AssetRefSerializationHelper.hpp"
#include <algorithm>
#include <exception>
#include <utility>

namespace world
{
    using json = nlohmann::json;

    // The keys are the ones that SceneSerialization::serializeEntity writes. test_hlod_source reads its output.
    namespace
    {
        // A mesh component as the file has it, and the place its entity is drawn at.
        struct SavedMesh
        {
            glm::mat4 transform{1.0f};
            const json* mesh = nullptr;
            const json* material = nullptr; // null: the entity has none
        };

        // Read as the scene loader does: only a boolean counts, and both flags are true by default.
        bool isSwitchedOff(const json& object, const char* flag)
        {
            const auto it = object.find(flag);
            return it != object.end() && it->is_boolean() && !it->get<bool>();
        }

        void readVector(const json& transform, const char* key, glm::vec3& out)
        {
            if (const auto it = transform.find(key); it != transform.end() && it->is_array() && it->size() >= 3)
                out = glm::vec3((*it)[0].get<float>(), (*it)[1].get<float>(), (*it)[2].get<float>());
        }

        glm::mat4 buildModelMatrix(const json& entity)
        {
            glm::vec3 position{0.0f};
            glm::vec3 rotation{0.0f};
            glm::vec3 scale{1.0f};
            if (const auto transform = entity.find("transform"); transform != entity.end())
            {
                readVector(*transform, "position", position);
                readVector(*transform, "rotation", rotation);
                readVector(*transform, "scale", scale);
            }

            // VK-1890: the same order as TransformComponent::getMatrix, or the HLOD is turned away from its entity.
            return math::composeMatrix(position, rotation, scale);
        }

        // The GUID text of a saved reference. Empty when it names no asset.
        std::string referencedAsset(const json& holder, const char* key)
        {
            const auto it = holder.find(key);
            if (it == holder.end() || !it->is_string())
                return {};
            const std::string& text = it->get_ref<const std::string&>();
            return text == asset::AssetRef::invalid().toHexString() ? std::string{} : text;
        }

        int32_t submeshIndexOf(const json& mesh)
        {
            const auto it = mesh.find("submeshIndex");
            return it != mesh.end() && it->is_number_integer() ? it->get<int32_t>() : -1;
        }

        // Calls `read(name, reference)` for each submesh that has a material of its own.
        template <typename Read>
        void forEachSubmeshMaterial(const SavedMesh& saved, const Read& read)
        {
            if (!saved.material)
                return;
            const auto materials = saved.material->find("subMeshMaterials");
            if (materials == saved.material->end() || !materials->is_object())
                return;
            for (const auto& [submesh, reference] : materials->items())
                read(submesh, reference);
        }

        bool isBakedRoot(const json& root)
        {
            if (neverStreams(readEntityStreamingTraitsFromJson(root)))
                return false;
            const auto transform = root.find("transform");
            return transform == root.end() || !isSwitchedOff(*transform, "isStatic");
        }

        // Follows scene::isActiveInScene: below an entity that is not active nothing is drawn.
        void appendMeshes(const json& entity, const glm::mat4& parent, std::vector<SavedMesh>& out)
        {
            if (isSwitchedOff(entity, "isActive"))
                return;

            const glm::mat4 transform = parent * buildModelMatrix(entity);
            if (!math::isFinite(transform))
                return; // drawn nowhere, and it would spoil the bounds of the whole bake

            if (const auto components = entity.find("components"); components != entity.end())
            {
                const auto mesh = components->find("mesh");
                if (mesh != components->end() && !referencedAsset(*mesh, "meshRef").empty())
                {
                    const auto material = components->find("material");
                    out.push_back({transform, &*mesh, material != components->end() ? &*material : nullptr});
                }
            }

            if (const auto children = entity.find("children"); children != entity.end() && children->is_array())
            {
                for (const json& child : *children)
                    appendMeshes(child, transform, out);
            }
        }

        std::vector<SavedMesh> findSavedMeshes(const std::vector<json>& rootEntities)
        {
            std::vector<SavedMesh> found;
            for (const json& root : rootEntities)
            {
                const size_t before = found.size();
                try
                {
                    if (isBakedRoot(root))
                        appendMeshes(root, glm::mat4(1.0f), found);
                }
                catch (const std::exception& e)
                {
                    // The sector loader leaves out the whole root entity too.
                    found.resize(before);
                    vfLogWarning("HLOD: a saved entity cannot be read and is left out: {}", e.what());
                }
            }
            return found;
        }
    }

    std::vector<HLODSourceMesh> collectHLODSources(const std::vector<json>& rootEntities)
    {
        std::vector<HLODSourceMesh> sources;
        for (const SavedMesh& saved : findSavedMeshes(rootEntities))
        {
            HLODSourceMesh source;
            source.transform = saved.transform;
            source.mesh = serialization::readAssetRef(*saved.mesh, "meshRef");
            source.submeshIndex = submeshIndexOf(*saved.mesh);
            if (!source.mesh.isValid())
                continue;

            if (saved.material)
                source.defaultMaterial = serialization::readAssetRef(*saved.material, "defaultMaterialRef");
            forEachSubmeshMaterial(saved, [&source](const std::string& submesh, const json& reference)
            {
                source.submeshMaterials[submesh] = serialization::readAssetRef(reference, "ref");
            });
            sources.push_back(std::move(source));
        }
        return sources;
    }

    std::vector<std::string> hlodSourceKeys(const std::vector<json>& rootEntities)
    {
        std::vector<std::string> keys;
        for (const SavedMesh& saved : findSavedMeshes(rootEntities))
        {
            json matrix = json::array();
            for (int column = 0; column < 4; ++column)
            {
                for (int row = 0; row < 4; ++row)
                    matrix.push_back(saved.transform[column][row]);
            }

            json submeshMaterials = json::object();
            forEachSubmeshMaterial(saved, [&submeshMaterials](const std::string& submesh, const json& reference)
            {
                submeshMaterials[submesh] = referencedAsset(reference, "ref");
            });

            const json key = {{"matrix", std::move(matrix)},
                              {"mesh", referencedAsset(*saved.mesh, "meshRef")},
                              {"submesh", submeshIndexOf(*saved.mesh)},
                              {"material", saved.material ? referencedAsset(*saved.material, "defaultMaterialRef")
                                                          : std::string{}},
                              {"submeshMaterials", std::move(submeshMaterials)}};
            // A submesh name that is not UTF-8 must not throw.
            keys.push_back(key.dump(-1, ' ', false, json::error_handler_t::replace));
        }
        std::ranges::sort(keys);
        return keys;
    }

} // namespace world
