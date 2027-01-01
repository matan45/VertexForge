#include <doctest.h>

#include "../graphics/render/material/MaterialSetPool.hpp"

#include <cctype>
#include <string>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// The texture cache of a classic mesh pipeline had one descriptor pool for 256 material sets. The 257th textured material
// of a scene took a set from the full pool, which throws. The cache now adds a pool.
// VK-1966: the cache of the material parameters refused the 257th material, which was drawn with the values of another.

using render::mesh::MaterialSetPool;
using render::mesh::poolWithRoom;

namespace
{
    // What MaterialTextureCache::allocateDescriptorSet does with its pools.
    size_t takeSet(std::vector<MaterialSetPool>& pools)
    {
        const size_t pool = poolWithRoom(pools);
        if (pool == pools.size()) pools.push_back({});
        ++pools[pool].setsInUse;
        return pool;
    }

    // cache is MaterialTextureCache or MaterialParameterBufferCache.
    std::string cacheSource(const std::string& cache)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        std::string code = repo_scan::stripComments(
            repo_scan::readFile(*root / "VFEngine/graphics/render/material" / (cache + ".cpp")));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    // Up to the next member function of the same cache.
    std::string bodyOf(const std::string& code, const std::string& signature)
    {
        const size_t name = signature.find("Material");
        const std::string scope = signature.substr(name, signature.find("::") + 2 - name);
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(scope, start + signature.size());
        return code.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }

    void checkInOrder(const std::string& code, const std::vector<std::string>& needles)
    {
        size_t from = 0;
        for (const std::string& needle : needles)
        {
            CAPTURE(needle);
            const size_t at = code.find(needle, from);
            REQUIRE(at != std::string::npos);
            from = at + needle.size();
        }
    }
}

TEST_SUITE("MaterialSetPools")
{
    TEST_CASE("a pool is added when all are full, and no pool holds more than its capacity")
    {
        std::vector<MaterialSetPool> pools;
        CHECK(poolWithRoom(pools) == pools.size());

        for (uint32_t i = 0; i < 2 * MaterialSetPool::CAPACITY + 88; ++i)
        {
            CAPTURE(i);
            REQUIRE(takeSet(pools) == i / MaterialSetPool::CAPACITY);
        }
        REQUIRE(pools.size() == 3);
        CHECK(pools[0].setsInUse == MaterialSetPool::CAPACITY);
        CHECK(pools[1].setsInUse == MaterialSetPool::CAPACITY);
        CHECK(pools[2].setsInUse == 88);
    }

    TEST_CASE("a set that was given back is used before a pool is added")
    {
        std::vector<MaterialSetPool> pools(2);
        pools[0].setsInUse = MaterialSetPool::CAPACITY;
        pools[1].setsInUse = MaterialSetPool::CAPACITY;
        CHECK(poolWithRoom(pools) == 2);

        --pools[0].setsInUse;
        CHECK(takeSet(pools) == 0);
        CHECK(poolWithRoom(pools) == 2);

        --pools[1].setsInUse;
        CHECK(takeSet(pools) == 1);
        CHECK(pools.size() == 2);
    }

    TEST_CASE("the texture cache takes, frees and destroys its sets in the pool they came from")
    {
        const std::string code = cacheSource("MaterialTextureCache");
        checkInOrder(bodyOf(code, "MaterialTextureCache::allocateDescriptorSet(){"),
                     {"constsize_tpool=poolWithRoom(descriptorPools);",
                      "if(pool==descriptorPools.size())addDescriptorPool();",
                      "allocInfo.descriptorPool=descriptorPools[pool].pool;", "++descriptorPools[pool].setsInUse;",
                      "return{set,pool};"});
        checkInOrder(bodyOf(code, "voidMaterialTextureCache::addDescriptorPool(){"),
                     {"MaterialSetPool::CAPACITY*material::MAX_MATERIAL_TEXTURES;",
                      "poolInfo.maxSets=MaterialSetPool::CAPACITY;", "descriptorPools.push_back("});
        checkInOrder(bodyOf(code, "voidMaterialTextureCache::invalidateMaterialDescriptorSet("),
                     {"MaterialSetPool&owner=descriptorPools[it->second.pool];",
                      "freeDescriptorSets(owner.pool,it->second.set);", "--owner.setsInUse;"});
        checkInOrder(bodyOf(code, "voidMaterialTextureCache::freeMaterialDescriptorSets(){"),
                     {"for(MaterialSetPool&entry:descriptorPools)", "resetDescriptorPool(entry.pool);",
                      "entry.setsInUse=0;", "materialDescriptorSets.clear();"});
        checkInOrder(bodyOf(code, "voidMaterialTextureCache::destroyDescriptorPools(){"),
                     {"for(constMaterialSetPool&entry:descriptorPools)", "destroyDescriptorPool(entry.pool);",
                      "descriptorPools.clear();", "materialDescriptorSets.clear();"});
        CHECK(bodyOf(code, "voidMaterialTextureCache::releaseMaterials(){").find("freeMaterialDescriptorSets();") !=
              std::string::npos);
        CHECK(bodyOf(code, "voidMaterialTextureCache::cleanUp(){").find("destroyDescriptorPools();") != std::string::npos);
        CHECK(bodyOf(code, "voidMaterialTextureCache::resetDescriptorResources(){").find("destroyDescriptorPools();") !=
              std::string::npos);
    }

    TEST_CASE("VK-1966: the parameter cache takes, frees and destroys its sets in the pool they came from")
    {
        const std::string code = cacheSource("MaterialParameterBufferCache");
        checkInOrder(bodyOf(code, "MaterialParameterBufferCache::getOrCreateEntry("),
                     {"constsize_tpool=poolWithRoom(descriptorPools);",
                      "if(pool==descriptorPools.size())addDescriptorPool();",
                      "allocInfo.descriptorPool=descriptorPools[pool].pool;", "entry.pool=pool;",
                      "++descriptorPools[pool].setsInUse;"});
        checkInOrder(bodyOf(code, "voidMaterialParameterBufferCache::addDescriptorPool(){"),
                     {"poolSize.descriptorCount=MaterialSetPool::CAPACITY;",
                      "poolInfo.maxSets=MaterialSetPool::CAPACITY;", "descriptorPools.push_back("});
        checkInOrder(bodyOf(code, "voidMaterialParameterBufferCache::destroyEntry("),
                     {"MaterialSetPool&owner=descriptorPools[entry.pool];",
                      "freeDescriptorSets(owner.pool,entry.descriptorSet);", "--owner.setsInUse;"});
        checkInOrder(bodyOf(code, "voidMaterialParameterBufferCache::cleanUp(){"),
                     {"invalidateAll();", "for(constMaterialSetPool&entry:descriptorPools)",
                      "destroyDescriptorPool(entry.pool);", "descriptorPools.clear();"});
        CHECK(code.find("entries.size()>=") == std::string::npos); // no limit on the number of materials
    }
}
