#pragma once

#include "../../mesh/MeshTypes.hpp"
#include "math/Frustum.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

namespace render::gpudriven
{
    // VK-1981: the shadow pages keep what the static casters drew into them, so a static caster that is gone, new or moved
    // has to name its place. The object count does not show it: the copies of a mesh share one object.
    class StaticCasters
    {
    private:
        struct Caster
        {
            uint64_t key = 0; // what is drawn, and where
            math::AABB worldBounds;
        };

        std::vector<Caster> casters; // in the order of the last draw list
        std::vector<Caster> removed;
        std::vector<Caster> added;
        std::vector<Caster> changed;

        static uint64_t mix(uint64_t hash, uint64_t value)
        {
            hash = (hash ^ value) * 0x9E3779B97F4A7C15ull;
            return hash ^ (hash >> 32);
        }

        template <typename DrawnMeshOf, typename Visit>
        static void forEachCaster(const std::vector<mesh::MeshRenderData>& drawList, const DrawnMeshOf& drawnMeshOf,
                                  const Visit& visit)
        {
            for (const mesh::MeshRenderData& mesh : drawList)
            {
                // Foliage has no entity. It comes and goes with the camera, and must not cost a page each time.
                if (!mesh.isStatic || mesh.entity == entt::null) continue;
                const auto drawn = drawnMeshOf(mesh.meshPath);
                if (!drawn) continue;

                uint64_t what = mix(std::hash<std::string>{}(mesh.meshPath), static_cast<uint32_t>(mesh.submeshIndex));
                for (const uint64_t word : std::bit_cast<std::array<uint64_t, 3>>(drawn->bounds)) what = mix(what, word);
                // Which level the shadow pass takes depends on the camera, so every one that gets ready counts. They only
                // grow in number until the whole mesh is released.
                what = mix(what, drawn->levels);

                const auto visitAt = [&](const glm::mat4& modelMatrix)
                {
                    uint64_t key = what;
                    for (const uint64_t word : std::bit_cast<std::array<uint64_t, 8>>(modelMatrix)) key = mix(key, word);
                    visit(key, drawn->bounds, modelMatrix);
                };
                const auto& copies = mesh.effectiveInstanceTransforms();
                if (copies.empty()) visitAt(mesh.modelMatrix);
                for (const auto& copy : copies) visitAt(copy.modelMatrix);
            }
        }

    public:
        // Finds the static casters that appeared or disappeared since the last call; a moved one did both.
        // `drawnMeshOf(meshPath)` is MergedMeshBuffer::getDrawnMesh: the local box and the ready levels of a mesh, or
        // nothing while it is not drawn yet. `visit(worldBounds)` is called for the place of each.
        template <typename DrawnMeshOf, typename Visit>
        void update(const std::vector<mesh::MeshRenderData>& drawList, const DrawnMeshOf& drawnMeshOf, const Visit& visit)
        {
            removed.clear();
            added.clear();
            changed.clear();

            // Runs every frame. The draw list mostly keeps its order, so comparing by position leaves little to sort.
            size_t count = 0;
            forEachCaster(drawList, drawnMeshOf, [&](uint64_t key, const math::AABB& bounds, const glm::mat4& modelMatrix)
            {
                const size_t position = count++;
                if (position < casters.size() && casters[position].key == key) return;

                added.push_back({key, bounds.getTransformed(modelMatrix)});
                if (position < casters.size())
                {
                    removed.push_back(casters[position]);
                    casters[position] = added.back();
                }
                else casters.push_back(added.back());
            });
            removed.insert(removed.end(), casters.begin() + static_cast<std::ptrdiff_t>(count), casters.end());
            casters.resize(count);

            // The order itself has no meaning: a caster that is in both lists only got another position.
            std::ranges::sort(removed, {}, &Caster::key);
            std::ranges::sort(added, {}, &Caster::key);
            std::ranges::set_symmetric_difference(removed, added, std::back_inserter(changed), {}, &Caster::key,
                                                  &Caster::key);
            for (const Caster& caster : changed) visit(caster.worldBounds);
        }
    };
}
