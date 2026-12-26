#include <doctest.h>
#include <impl/navigation/MeshNavGeometry.hpp>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>

// VK-1716: a navigation bake takes LOD 0 of the submesh an entity uses. A VK-1621 road is one .vfMesh
// with a submesh per chunk, each chunk entity using its own submesh at its own origin.

namespace
{
    // One triangle per submesh, at x = submesh index in the mesh's local space.
    resource::MeshesData threeChunkMesh()
    {
        resource::MeshesData mesh;
        for (int chunk = 0; chunk < 3; ++chunk)
        {
            resource::MeshData submesh;
            resource::LODLevel lod0;
            for (int corner = 0; corner < 3; ++corner)
            {
                resource::Vertex vertex{};
                vertex.position = glm::vec3(static_cast<float>(chunk), 0.0f, static_cast<float>(corner));
                lod0.vertices.push_back(vertex);
            }
            lod0.indices = {0, 1, 2};
            resource::LODLevel lod1 = lod0; // a coarser LOD that must never be collected
            submesh.lodLevels = {lod0, lod1};
            mesh.meshes.push_back(submesh);
        }
        return mesh;
    }

    glm::vec3 vertexAt(const navigation::NavmeshInputGeometry& geometry, int index)
    {
        return {geometry.vertices[index * 3], geometry.vertices[index * 3 + 1], geometry.vertices[index * 3 + 2]};
    }
}

TEST_SUITE("MeshNavGeometry")
{
    TEST_CASE("three chunk entities sharing one mesh give exactly three chunks, each at its place")
    {
        const resource::MeshesData mesh = threeChunkMesh();
        navigation::NavmeshInputGeometry geometry;
        int verts = 0;
        int tris = 0;

        // Chunk i sits at (100 * i, 0, 0) and uses submesh i.
        for (int chunk = 0; chunk < 3; ++chunk)
        {
            const glm::mat4 model = glm::translate(glm::mat4(1.0f), glm::vec3(100.0f * chunk, 0.0f, 0.0f));
            services::appendMeshLod0Geometry(mesh, chunk, model, geometry, verts, tris);
        }

        CHECK(geometry.getTriangleCount() == 3); // one per chunk, not 3 x 3
        CHECK(tris == 3);
        CHECK(verts == 9);
        for (int chunk = 0; chunk < 3; ++chunk)
        {
            CAPTURE(chunk);
            // Submesh i's first vertex is at local x = i, placed by chunk i's own origin.
            const glm::vec3 first = vertexAt(geometry, chunk * 3);
            CHECK(first.x == doctest::Approx(100.0f * chunk + chunk));
            CHECK(geometry.triangles[chunk * 3] == chunk * 3);
        }
    }

    TEST_CASE("-1 keeps meaning every submesh")
    {
        const resource::MeshesData mesh = threeChunkMesh();
        navigation::NavmeshInputGeometry geometry;
        int verts = 0;
        int tris = 0;
        services::appendMeshLod0Geometry(mesh, -1, glm::mat4(1.0f), geometry, verts, tris);
        CHECK(geometry.getTriangleCount() == 3);
        CHECK(verts == 9);
    }

    TEST_CASE("an out-of-range submesh index collects nothing")
    {
        const resource::MeshesData mesh = threeChunkMesh();
        navigation::NavmeshInputGeometry geometry;
        int verts = 0;
        int tris = 0;
        services::appendMeshLod0Geometry(mesh, 3, glm::mat4(1.0f), geometry, verts, tris);
        CHECK(geometry.getTriangleCount() == 0);
        CHECK(verts == 0);
        CHECK(tris == 0);
    }
}
