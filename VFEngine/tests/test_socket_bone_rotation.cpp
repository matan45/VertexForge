#include <doctest.h>

#include <animation/AnimationDataCache.hpp>
#include <animation/AnimationLayerStack.hpp>
#include <animation/SocketAttachmentUpdater.hpp>
#include <animator/AnimatorAsset.hpp>
#include <animator/AnimatorTypes.hpp>
#include <animator/SocketMath.hpp>
#include <asset/AssetRef.hpp>
#include <components/Components.hpp>
#include <config/Config.hpp>
#include <controllers/preview/PrefabRigAssembly.hpp>
#include <resource/EndianUtils.hpp>
#include <resource/Types.hpp>
#include <scene/EntityRegistry.hpp>

#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

#include "test_animation_fixtures.hpp" // pulls <windows.h>: keep it last

// VK-1893: a socket followed its bone's position but not its rotation, so an attached weapon kept pointing the same way
// while the hand turned. The game, the prefab rig and the previews now share animator::SocketMath. VK-1890: the attached
// entity's own rotation is composed in TransformComponent's order.

namespace
{
    using namespace animation_fixtures;
    using animator::skinnedSocketModelTransform;

    const glm::vec3 kX(1.0f, 0.0f, 0.0f);
    const glm::vec3 kY(0.0f, 1.0f, 0.0f);
    const glm::vec3 kZ(0.0f, 0.0f, 1.0f);

    glm::mat4 moved(const glm::vec3& v) { return glm::translate(glm::mat4(1.0f), v); }

    glm::mat4 turned(float degrees, const glm::vec3& axis)
    {
        return glm::rotate(glm::mat4(1.0f), glm::radians(degrees), axis);
    }

    glm::mat4 scaled(float factor) { return glm::scale(glm::mat4(1.0f), glm::vec3(factor)); }

    glm::vec3 originOf(const glm::mat4& m) { return glm::vec3(m[3]); }

    bool sameMatrix(const glm::mat4& a, const glm::mat4& b, float tolerance = 1e-5f)
    {
        for (int column = 0; column < 4; ++column)
            for (int row = 0; row < 4; ++row)
                if (!(std::abs(a[column][row] - b[column][row]) <= tolerance))
                    return false;
        return true;
    }

    animator::SocketDefinition socketOn(int32_t bone, const glm::vec3& offset,
                                        const glm::quat& rotation = glm::quat(1.0f, 0.0f, 0.0f, 0.0f))
    {
        animator::SocketDefinition socket;
        socket.name = "Grip";
        socket.boneIndex = bone;
        socket.localPosition = offset;
        socket.localRotation = rotation;
        return socket;
    }

    void writeString(std::ostream& out, const std::string& text)
    {
        resource::endian::writeLE<uint32_t>(out, static_cast<uint32_t>(text.size()));
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }

    void writeMatrix(std::ostream& out, const glm::mat4& m)
    {
        for (int column = 0; column < 4; ++column)
            for (int row = 0; row < 4; ++row)
                resource::endian::writeLE<float>(out, m[column][row]);
    }

    void writeHeader(std::ostream& out, resource::FileType type)
    {
        resource::endian::writeLE<uint8_t>(out, static_cast<uint8_t>(type));
        resource::endian::writeLE<uint32_t>(out, AssetFormatVersion::major);
        resource::endian::writeLE<uint32_t>(out, AssetFormatVersion::minor);
        resource::endian::writeLE<uint32_t>(out, AssetFormatVersion::patch);
    }

    struct ChainBone
    {
        std::string name;
        glm::mat4 local; // its bind pose, relative to the bone before it
    };

    // test_static_mesh_socket.cpp's minimal .vfMesh: no submesh, a chain of bones, and one SOK2 socket on one of them.
    void writeSkinnedMesh(const std::string& path, const std::vector<ChainBone>& bones, const glm::mat4& globalInverse,
                          const animator::SocketDefinition& socket)
    {
        namespace endian = resource::endian;
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        REQUIRE(f.is_open());
        writeHeader(f, resource::FileType::MESH);
        endian::writeLE<uint32_t>(f, 0u); // submeshes
        endian::writeLE<uint32_t>(f, 0u); // compression flags
        endian::writeLE<uint8_t>(f, 1u);  // has skinning
        endian::writeLE<uint32_t>(f, static_cast<uint32_t>(bones.size()));
        for (std::size_t i = 0; i < bones.size(); ++i)
        {
            writeString(f, bones[i].name);
            endian::writeLE<int32_t>(f, static_cast<int32_t>(i) - 1); // parent
            writeMatrix(f, bones[i].local);  // offset
            writeMatrix(f, glm::mat4(1.0f)); // pre-transform
        }
        glm::mat4 bindPose(1.0f);
        for (const ChainBone& bone : bones)
        {
            bindPose = bindPose * bone.local;
            writeMatrix(f, glm::inverse(bindPose));
        }
        writeMatrix(f, globalInverse);

        endian::writeLE<uint32_t>(f, 0x534F4B32u); // 'SOK2'
        endian::writeLE<uint32_t>(f, 2u);
        endian::writeLE<uint32_t>(f, 1u);
        writeString(f, socket.name);
        writeString(f, bones.at(static_cast<std::size_t>(socket.boneIndex)).name);
        for (const float value : {socket.localPosition.x, socket.localPosition.y, socket.localPosition.z,
                                  socket.localRotation.w, socket.localRotation.x, socket.localRotation.y,
                                  socket.localRotation.z})
            endian::writeLE<float>(f, value);
    }

    // test_animation_clip_reload.cpp's layout: one second in which "Root" stays at the origin.
    void writeStillClip(const std::string& path)
    {
        namespace endian = resource::endian;
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        REQUIRE(f.is_open());
        writeHeader(f, resource::FileType::ANIMATION);
        writeString(f, "still");
        endian::writeLE<float>(f, 24.0f); // duration in ticks
        endian::writeLE<float>(f, 24.0f); // ticks per second
        endian::writeLE<uint32_t>(f, 1u); // channels
        writeString(f, "Root");
        endian::writeLE<uint32_t>(f, 1u); // position keys: time, xyz
        for (int i = 0; i < 4; ++i)
            endian::writeLE<float>(f, 0.0f);
        endian::writeLE<uint32_t>(f, 0u); // rotation keys
        endian::writeLE<uint32_t>(f, 0u); // scaling keys
        endian::writeLE<uint32_t>(f, 0u); // events
    }

    // A temporary folder, a parent entity and an attached child, and an updater without animators.
    class AttachedPair
    {
    public:
        fs::path dir;
        entt::entity parent = entt::null;
        entt::entity child = entt::null;
        entt::entity sceneParent = entt::null;

        explicit AttachedPair(const char* folder)
        {
            static int instance = 0; // every SUBCASE runs the case again
            dir = fs::temp_directory_path() / (std::string(folder) + "_" + std::to_string(instance++));
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir);

            scene::EntityRegistry::init(); // idempotent
            auto& registry = scene::EntityRegistry::getRegistry();
            parent = registry.create();
            child = registry.create();
            registry.emplace<components::WorldTransformComponent>(parent).worldMatrix = parentWorld();
            registry.emplace<components::TransformComponent>(child).rotation = glm::vec3(-90.0f, 14.0f, -5.0f);
            auto& attachment = registry.emplace<components::SocketAttachmentComponent>(child);
            attachment.parentEntity = parent;
            attachment.socketName = "Grip";
        }

        ~AttachedPair()
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            for (const entt::entity entity : {child, parent, sceneParent})
                if (registry.valid(entity))
                    registry.destroy(entity);
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        AttachedPair(const AttachedPair&) = delete;
        AttachedPair& operator=(const AttachedPair&) = delete;

        static glm::mat4 parentWorld() { return moved({4.0f, 0.0f, -2.0f}) * turned(35.0f, kY); }

        components::SocketAttachmentComponent& attachment() const
        {
            return scene::EntityRegistry::getRegistry().get<components::SocketAttachmentComponent>(child);
        }

        components::TransformComponent& transform() const
        {
            return scene::EntityRegistry::getRegistry().get<components::TransformComponent>(child);
        }

        // As the updater resolves the socket of a static mesh, without a file.
        void useStaticSocket(const animator::SocketDefinition& socket) const
        {
            attachment().cachedSocketIndex = 0;
            attachment().parentKind = components::SocketAttachmentComponent::ParentKind::Static;
            attachment().cachedStaticSocketOffset = socket.getLocalOffsetMatrix();
        }

        // The child's parent in the scene hierarchy: another entity than the one with the socket.
        void setSceneParent(const glm::mat4& world)
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            sceneParent = registry.create();
            registry.emplace<components::WorldTransformComponent>(sceneParent).worldMatrix = world;
            registry.emplace<components::ParentComponent>(child).parent = sceneParent;
        }

        // The child's own rotation, as TransformComponent composes it (its position is not part of an attachment).
        glm::mat4 childLocal() const
        {
            components::TransformComponent own = transform();
            own.position = glm::vec3(0.0f);
            return own.getMatrix();
        }

        glm::mat4 updatedChildWorld()
        {
            animation::SocketAttachmentUpdater updater(animators, cache);
            updater.update();
            const auto* world =
                scene::EntityRegistry::getRegistry().try_get<components::WorldTransformComponent>(child);
            REQUIRE(world != nullptr);
            return world->worldMatrix;
        }

    private:
        std::unordered_map<entt::entity, std::unique_ptr<animation::AnimationLayerStack>> animators;
        animation::AnimationDataCache cache;
    };
}

TEST_SUITE("Socket bone rotation")
{
    TEST_CASE("VK-1893 a socket turns with its bone, and so does its offset")
    {
        const std::vector<glm::mat4> bindPoses = {moved({0.0f, 1.0f, 0.0f})};
        // The bone turns 90 degrees about Z at its own joint: palette = pose * inverse bind.
        const std::vector<glm::mat4> palette = {bindPoses[0] * turned(90.0f, kZ) * glm::inverse(bindPoses[0])};

        const glm::mat4 out = skinnedSocketModelTransform(palette, bindPoses, socketOn(0, {0.5f, 0.0f, 0.0f}));
        CHECK(closeTo(glm::vec3(out[0]), kY, 1e-5f)); // it stayed +X
        CHECK(closeTo(glm::vec3(out[1]), -kX, 1e-5f));
        CHECK(closeTo(originOf(out), glm::vec3(0.0f, 1.5f, 0.0f), 1e-5f)); // it was (0.5, 1, 0)

        // The socket's own rotation comes after the bone's: order matters when the axes differ.
        const glm::quat own = glm::angleAxis(glm::radians(90.0f), kX);
        const glm::mat4 rotated = skinnedSocketModelTransform(palette, bindPoses, socketOn(0, glm::vec3(0.0f), own));
        CHECK(sameMatrix(rotated, moved({0.0f, 1.0f, 0.0f}) * turned(90.0f, kZ) * turned(90.0f, kX)));
    }

    TEST_CASE("VK-1893 the bind pose's own rotation counts, also without a palette")
    {
        const std::vector<glm::mat4> bindPoses = {moved({2.0f, 0.0f, 0.0f}) * turned(90.0f, kZ)};
        const animator::SocketDefinition socket = socketOn(0, {1.0f, 0.0f, 0.0f});
        const glm::mat4 expected = moved({2.0f, 1.0f, 0.0f}) * turned(90.0f, kZ);

        CHECK(sameMatrix(skinnedSocketModelTransform({glm::mat4(1.0f)}, bindPoses, socket), expected));
        CHECK(sameMatrix(skinnedSocketModelTransform({}, bindPoses, socket), expected));
    }

    TEST_CASE("VK-1893 the bone's scale reaches neither the socket's axes nor its offset")
    {
        const animator::SocketDefinition socket = socketOn(0, {0.0f, 0.0f, 0.25f});
        const glm::mat4 rigid = moved({0.0f, 1.0f, 0.0f}) * turned(40.0f, {1.0f, 2.0f, 3.0f});
        const glm::mat4 expected = rigid * moved(socket.localPosition);

        SUBCASE("an import scale in the bind pose")
        {
            CHECK(sameMatrix(skinnedSocketModelTransform({}, {rigid * scaled(0.01f)}, socket), expected));
        }
        SUBCASE("an animated scale")
        {
            const std::vector<glm::mat4> palette = {rigid * scaled(2.0f) * glm::inverse(rigid)};
            CHECK(sameMatrix(skinnedSocketModelTransform(palette, {rigid}, socket), expected));
        }
        SUBCASE("a mirrored bone gives a rotation, not a reflection")
        {
            const glm::mat4 mirrored = rigid * glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, 1.0f));
            const glm::mat4 out = skinnedSocketModelTransform({}, {mirrored}, socket);
            CHECK(glm::determinant(glm::mat3(out)) == doctest::Approx(1.0f));
            CHECK(closeTo(originOf(out), originOf(expected), 1e-5f)); // the offset is along an axis that is not flipped
        }
        SUBCASE("a collapsed bone stays finite")
        {
            const glm::mat4 out = skinnedSocketModelTransform({}, {moved({0.0f, 1.0f, 0.0f}) * scaled(0.0f)}, socket);
            CHECK(sameMatrix(out, moved({0.0f, 1.0f, 0.25f})));
        }
    }

    TEST_CASE("VK-1893 a socket without a bone keeps its offset, an unknown bone gives identity")
    {
        const std::vector<glm::mat4> matrices = {moved({9.0f, 9.0f, 9.0f})};
        const animator::SocketDefinition boneless = socketOn(-1, {1.0f, 2.0f, 3.0f}, glm::angleAxis(0.5f, kY));
        CHECK(sameMatrix(skinnedSocketModelTransform(matrices, matrices, boneless), boneless.getLocalOffsetMatrix()));
        CHECK(sameMatrix(skinnedSocketModelTransform(matrices, matrices, socketOn(1, {1.0f, 2.0f, 3.0f})),
                         glm::mat4(1.0f)));
    }

    TEST_CASE("VK-1893 the layer stack and the prefab rig put a socket at the same turned place")
    {
        const resource::SkeletonData skeleton = makeRigSkeleton();
        const resource::AnimationData clip = makeRigClip(); // the armature turns about Y
        animator::AnimatorState state;
        state.id = 1;
        state.name = "Only";
        state.animationRef = clipRef(0xD1ull, "rig");
        animator::AnimationLayerData layer;
        layer.graph.states.push_back(state);
        layer.graph.defaultStateId = 1;
        animator::AnimatorData data;
        data.layers.push_back(layer);
        animation::AnimationLayerStack stack;
        stack.initialize(data, &skeleton,
                         [&clip](const std::string&) -> const resource::AnimationData* { return &clip; });
        stack.update(0.8f);
        REQUIRE(stack.getBoneMatrices().size() == 3u);

        const std::vector<animator::SocketDefinition> sockets = {socketOn(2, {0.0f, 0.0f, 0.5f})};
        std::vector<glm::mat4> out;
        stack.computeSocketTransforms(sockets, out);
        REQUIRE(out.size() == 1u);

        const glm::mat4 bone = stack.getBoneMatrices()[2] * skeleton.bindPoses[2];
        REQUIRE_FALSE(closeTo(glm::vec3(bone[0]), kX, 0.1f)); // the bone did turn
        CHECK(closeTo(glm::vec3(out[0][0]), glm::vec3(bone[0]), 1e-5f));
        CHECK(closeTo(originOf(out[0]), glm::vec3(bone * glm::vec4(0.0f, 0.0f, 0.5f, 1.0f)), 1e-5f));
        CHECK(sameMatrix(out[0], controllers::prefabrig::socketModelTransform(stack.getBoneMatrices(),
                                                                              skeleton.bindPoses, sockets[0])));

        // A ragdoll is drawn with its own palette (VK-1880), and its sockets turn with that one.
        const std::vector<glm::mat4> ragdoll(3, turned(90.0f, kX));
        stack.computeSocketTransforms(sockets, ragdoll, out);
        REQUIRE(out.size() == 1u);
        CHECK(sameMatrix(out[0], turned(90.0f, kX) * moved({0.0f, 0.0f, 0.5f})));
    }

    TEST_CASE("VK-1893 an object on a skinned mesh without an animator sits on the bind pose")
    {
        AttachedPair pair("VertexForge_VK1893_Skinned");
        const glm::mat4 bindPose = moved({0.0f, 1.5f, 0.0f}) * turned(90.0f, kZ);
        const animator::SocketDefinition socket = socketOn(0, {0.2f, 0.0f, 0.0f}, glm::angleAxis(0.3f, kY));
        const std::string mesh = (pair.dir / "hero.vfMesh").generic_string();
        // A global inverse that is not identity: the bind pose is in mesh space already, so it must not be applied.
        writeSkinnedMesh(mesh, {{"Root", bindPose}}, turned(-90.0f, kX) * scaled(0.5f), socket);
        scene::EntityRegistry::getRegistry().emplace<components::MeshComponent>(pair.parent).meshRef =
            clipRef(0x1893ull, mesh);

        const glm::mat4 expected =
            AttachedPair::parentWorld() * bindPose * socket.getLocalOffsetMatrix() * pair.childLocal();
        CHECK(sameMatrix(pair.updatedChildWorld(), expected));
        CHECK((pair.attachment().parentKind == components::SocketAttachmentComponent::ParentKind::Skinned));

        // The prefab rig put such a child at the socket's plain offset, without the bone.
        controllers::PrefabRigDesc desc;
        desc.parts.resize(2);
        desc.parts[0].meshPath = mesh;
        desc.parts[0].localTransform = AttachedPair::parentWorld();
        desc.parts[1].parentPartIndex = 0;
        desc.parts[1].attachParentSocket = "Grip";
        desc.parts[1].attachChildRotation = pair.transform().rotation;
        controllers::PrefabRigAssembly rig;
        REQUIRE(rig.build(desc));
        rig.update(kFrame);
        CHECK(sameMatrix(rig.partWorld(1), expected));
        CHECK(rig.isSkeletalPart(0));
        CHECK(rig.boneMatrices(0).size() == 1u);
        CHECK_FALSE(rig.isSkeletalPart(1));
    }

    TEST_CASE("VK-1893 the local position of an attached entity is in the space of its scene parent")
    {
        AttachedPair pair("VertexForge_VK1893_SceneParent");
        const animator::SocketDefinition socket = socketOn(-1, {0.0f, 0.4f, 0.0f}, glm::angleAxis(0.7f, kX));
        pair.useStaticSocket(socket);
        const glm::vec3 before(1.0f, 2.0f, 3.0f);
        pair.transform().position = before;
        const glm::mat4 expected = AttachedPair::parentWorld() * socket.getLocalOffsetMatrix() * pair.childLocal();

        SUBCASE("without a parent it is the world position")
        {
            CHECK(sameMatrix(pair.updatedChildWorld(), expected));
            CHECK(closeTo(pair.transform().position, originOf(expected), 1e-5f));
        }
        SUBCASE("a moved, turned and scaled parent")
        {
            const glm::mat4 parentWorld = moved({10.0f, 2.0f, 0.0f}) * turned(90.0f, kY) * scaled(2.0f);
            pair.setSceneParent(parentWorld);
            CHECK(sameMatrix(pair.updatedChildWorld(), expected)); // it is drawn on the socket all the same
            // It held the world position here too, so the entity jumped as soon as the socket let go of it.
            CHECK(closeTo(glm::vec3(parentWorld * glm::vec4(pair.transform().position, 1.0f)), originOf(expected), 1e-4f));
            CHECK((pair.transform().rotation == glm::vec3(-90.0f, 14.0f, -5.0f))); // still the offset from the socket
        }
        SUBCASE("a parent scaled to nothing: no local position leads to the socket")
        {
            pair.setSceneParent(scaled(0.0f));
            CHECK(sameMatrix(pair.updatedChildWorld(), expected));
            CHECK((pair.transform().position == before));
        }
    }

    TEST_CASE("VK-1893 the children of an attached entity move with it")
    {
        AttachedPair pair("VertexForge_VK1893_Children");
        pair.useStaticSocket(socketOn(-1, {0.0f, 0.4f, 0.0f}, glm::angleAxis(0.7f, kX)));

        // child > muzzle > flash, and another child of muzzle that a socket of its own places.
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity muzzle = registry.create();
        const entt::entity flash = registry.create();
        const entt::entity attached = registry.create();
        registry.emplace<components::ChildrenComponent>(pair.child).children = {muzzle};
        registry.emplace<components::ChildrenComponent>(muzzle).children = {flash, attached};
        const glm::mat4 elsewhere = moved({7.0f, 7.0f, 7.0f});
        for (const entt::entity entity : {muzzle, flash, attached})
        {
            auto& transform = registry.emplace<components::TransformComponent>(entity);
            transform.position = glm::vec3(0.0f, 0.0f, 1.0f);
            transform.rotation = glm::vec3(0.0f, 90.0f, 0.0f);
            transform.isDirty = false; // the scene graph would leave a clean child where it is
            registry.emplace<components::WorldTransformComponent>(entity).worldMatrix = elsewhere;
        }
        registry.emplace<components::SocketAttachmentComponent>(attached).parentEntity = pair.parent; // no such socket

        const glm::mat4 local = registry.get<components::TransformComponent>(muzzle).getMatrix();
        const glm::mat4 childWorld = pair.updatedChildWorld();
        CHECK(sameMatrix(registry.get<components::WorldTransformComponent>(muzzle).worldMatrix, childWorld * local));
        CHECK(sameMatrix(registry.get<components::WorldTransformComponent>(flash).worldMatrix,
                         childWorld * local * local));
        CHECK(sameMatrix(registry.get<components::WorldTransformComponent>(attached).worldMatrix, elsewhere));

        for (const entt::entity entity : {muzzle, flash, attached})
            registry.destroy(entity);
    }

    TEST_CASE("VK-1893 an entity taken off its socket stays as it was drawn")
    {
        AttachedPair pair("VertexForge_VK1893_Release");
        pair.useStaticSocket(socketOn(-1, {0.0f, 0.4f, 0.0f}, glm::angleAxis(0.7f, kX)));
        pair.transform().scale = glm::vec3(0.5f, -0.5f, 3.0f);

        glm::mat4 parentWorld = moved({10.0f, 2.0f, 0.0f}) * turned(90.0f, kY) * scaled(2.0f);
        SUBCASE("under a scene parent") {}
        SUBCASE("under a mirrored one")
        {
            parentWorld = parentWorld * glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, 1.0f));
        }
        pair.setSceneParent(parentWorld);

        const glm::mat4 drawn = pair.updatedChildWorld();
        animation::SocketAttachmentUpdater::releaseInPlace(pair.child);
        CHECK(sameMatrix(parentWorld * pair.transform().getMatrix(), drawn, 1e-4f));
    }

    TEST_CASE("VK-1893 taking off an entity that no socket has placed changes nothing")
    {
        AttachedPair pair("VertexForge_VK1893_Unplaced");
        pair.setSceneParent(moved({10.0f, 2.0f, 0.0f}));
        scene::EntityRegistry::getRegistry().emplace<components::WorldTransformComponent>(pair.child).worldMatrix =
            moved({7.0f, 7.0f, 7.0f});
        const glm::vec3 before(1.0f, 2.0f, 3.0f);
        pair.transform().position = before;

        SUBCASE("its socket was never found")
        {
            REQUIRE(pair.attachment().cachedSocketIndex < 0);
        }
        SUBCASE("the link is switched off")
        {
            pair.useStaticSocket(socketOn(-1, glm::vec3(0.0f)));
            pair.attachment().isActive = false;
        }
        animation::SocketAttachmentUpdater::releaseInPlace(pair.child);
        CHECK((pair.transform().position == before));
        CHECK((pair.transform().rotation == glm::vec3(-90.0f, 14.0f, -5.0f)));
    }

    TEST_CASE("VK-1893 the prefab rig moves what hangs on a bone after IK has moved the bone")
    {
        AttachedPair pair("VertexForge_VK1893_RigIK"); // for its folder
        const std::string mesh = (pair.dir / "arm.vfMesh").generic_string();
        const std::string clip = (pair.dir / "arm_still.vfAnim").generic_string();
        const std::string animatorPath = (pair.dir / "arm.vfAnimator").generic_string();
        // A straight arm along +Y: the elbow at 1, the hand at 2. The socket is half way down the forearm.
        writeSkinnedMesh(mesh, {{"Root", glm::mat4(1.0f)}, {"Elbow", moved(kY)}, {"Hand", moved(kY)}}, glm::mat4(1.0f),
                         socketOn(1, {0.0f, 0.5f, 0.0f}));
        writeStillClip(clip);

        animator::AnimatorState still;
        still.id = 1;
        still.name = "Still";
        still.animationRef = asset::AssetRef::fromPath(clip);
        animator::AnimatorData data;
        data.name = "arm";
        data.graph.states.push_back(still);
        data.graph.defaultStateId = 1;
        data.graph.nextStateId = 2;
        REQUIRE(animator::AnimatorAsset::save(animatorPath, data));

        const glm::mat4 bodyWorld = AttachedPair::parentWorld();
        controllers::PrefabRigDesc desc;
        desc.parts.resize(3);
        desc.parts[0].meshPath = mesh;
        desc.parts[0].animatorPath = animatorPath;
        desc.parts[0].localTransform = bodyWorld;
        desc.parts[1].parentPartIndex = 0;
        desc.parts[1].attachParentSocket = "Grip";
        desc.parts[2].localTransform = bodyWorld * moved({1.0f, 1.0f, 0.0f}); // what the hand reaches for
        controllers::PrefabRigIK reach;
        reach.chain.chainName = "Arm";
        reach.chain.chainBoneNames = {"Root", "Elbow", "Hand"};
        reach.chain.tipBoneName = "Hand";
        reach.bodyPartIndex = 0;
        reach.targetPartIndex = 2;
        reach.targetSocketName = "Target";
        desc.ik.push_back(reach);

        controllers::PrefabRigAssembly rig;
        REQUIRE(rig.build(desc));
        animator::SocketDefinition target = socketOn(-1, glm::vec3(0.0f));
        target.name = "Target";
        rig.editableSockets(2).push_back(target);
        rig.reresolveSocketBindings();
        rig.update(kFrame);

        // The forearm turned from +Y to +X at the elbow, which stayed where it was.
        REQUIRE(rig.boneMatrices(0).size() == 3u);
        const glm::mat4 hand = rig.boneMatrices(0)[2] * rig.skeleton(0).bindPoses[2];
        REQUIRE(closeTo(originOf(hand), glm::vec3(1.0f, 1.0f, 0.0f), 1e-3f));
        // It stayed at (0, 1.5, 0), on the forearm as it was before IK.
        const glm::mat4 expected = bodyWorld * moved({0.5f, 1.0f, 0.0f}) * turned(-90.0f, kZ);
        CHECK(sameMatrix(rig.partWorld(1), expected, 1e-3f));

        // At half weight the hand goes half way. A transform edit, a seek and a frame step resolve the rig again
        // between two updates: they solved IK on the pose it had already bent, so the hand went half way once more.
        rig.editableChains()[0].weight = 0.5f;
        rig.update(kFrame);
        const auto handAt = [&rig] { return originOf(rig.boneMatrices(0)[2] * rig.skeleton(0).bindPoses[2]); };
        const glm::vec3 halfWay(0.5f, 1.5f, 0.0f);
        REQUIRE(closeTo(handAt(), halfWay, 1e-3f));
        const glm::mat4 attached = rig.partWorld(1);
        REQUIRE(rig.updateTransformsFromDesc(desc));
        CHECK(closeTo(handAt(), halfWay, 1e-3f));
        CHECK(sameMatrix(rig.partWorld(1), attached));
        rig.setNormalizedTime(0, 0.5f);
        CHECK(closeTo(handAt(), halfWay, 1e-3f));
        rig.stepFrame(0, 1);
        CHECK(closeTo(handAt(), halfWay, 1e-3f));
        CHECK(sameMatrix(rig.partWorld(1), attached));
    }

    TEST_CASE("VK-1890 an attached entity's rotation is composed as TransformComponent composes it")
    {
        AttachedPair pair("VertexForge_VK1890_Static");
        const animator::SocketDefinition socket = socketOn(-1, {0.0f, 0.4f, 0.0f}, glm::angleAxis(0.7f, kX));
        auto& attachment = pair.attachment();
        attachment.cachedSocketIndex = 0;
        attachment.parentKind = components::SocketAttachmentComponent::ParentKind::Static;
        attachment.cachedStaticSocketOffset = socket.getLocalOffsetMatrix();

        const glm::mat4 socketWorld = AttachedPair::parentWorld() * socket.getLocalOffsetMatrix();
        const glm::mat4 expected = socketWorld * pair.childLocal();
        CHECK(sameMatrix(pair.updatedChildWorld(), expected));
        CHECK(sameMatrix(controllers::prefabrig::composeChildWorld(socketWorld, glm::vec3(-90.0f, 14.0f, -5.0f),
                                                                   glm::vec3(1.0f)), expected));

        // These angles tell the two orders apart.
        const glm::mat4 otherOrder = glm::mat4_cast(glm::quat(glm::radians(glm::vec3(-90.0f, 14.0f, -5.0f))));
        REQUIRE_FALSE(sameMatrix(pair.childLocal(), otherOrder, 0.05f));
    }

    TEST_CASE("VK-1893 the prefab rig feeds IK with a grip on the skinned part's bone")
    {
        const std::vector<glm::mat4> bindPoses = {moved({0.0f, 1.0f, 0.0f})};
        const std::vector<glm::mat4> palette = {moved({3.0f, 0.0f, 0.0f}) * bindPoses[0] * turned(90.0f, kZ) *
                                                glm::inverse(bindPoses[0])};
        const animator::SocketDefinition grip = socketOn(0, {0.5f, 0.0f, 0.0f});
        const glm::vec3 target = controllers::prefabrig::ikTargetFromSocket(
            moved({10.0f, 0.0f, 0.0f}), controllers::prefabrig::socketModelTransform(palette, bindPoses, grip));
        CHECK(closeTo(target, glm::vec3(13.0f, 1.5f, 0.0f), 1e-5f)); // it was (10.5, 0, 0), the offset alone

        const std::string rig = compactSource("VFEngine/graphics/controllers/preview/PrefabRigAssembly.cpp");
        CHECK(countOf(rig, "parentSocketModel=socketModel(parent,parent.sockets[part.parentSocketIndex]);") == 1u);
        CHECK(countOf(rig, "prefabrig::ikTargetFromSocket(targetPart.partWorld,socketModel(targetPart,grip));") == 1u);
    }

    TEST_CASE("VK-1893 every place that puts a socket on a bone uses the shared formula")
    {
        for (const char* path : {"VFEngine/graphics/animation/AnimationLayerStackControls.cpp",
                                 "VFEngine/graphics/animation/SocketAttachmentUpdater.cpp",
                                 "VFEngine/graphics/controllers/preview/PrefabRigAssembly.cpp",
                                 "VFEngine/core/adapters/physics/SocketAdapter.cpp",
                                 "VFEngine/editor/windows/animation/AnimationViewport.cpp"})
        {
            INFO(path);
            const std::string source = compactSource(path);
            CHECK(countOf(source, "animator::skinnedSocketModelTransform(") + countOf(source, "animator::socketOnBone(") >= 1u);
            CHECK(countOf(source, "+socket.localPosition") == 0u);
        }

        // The state machine's own copy had lost even the socket's rotation. Its one caller, a socket query before the
        // updater has seen the animator, reads the palette the entity is drawn with instead.
        CHECK(countOf(compactSource("VFEngine/graphics/animation/AnimatorStateMachine.hpp"), "computeSocketTransforms") == 0u);
        const std::string adapter = compactSource("VFEngine/core/adapters/physics/SocketAdapter.cpp");
        CHECK(countOf(adapter, "physicsAnim&&!physicsAnim->overrideBoneMatrices.empty()?&physicsAnim->overrideBoneMatrices"
                               ":animSystem.findDrawnPalette(parent);") == 1u);
        CHECK(countOf(adapter, "socketModel=animator::skinnedSocketModelTransform(*palette,skeleton->bindPoses,"
                               "skeleton->sockets[socketIdx]);") == 1u);
        // Without an animator there is no palette, and the socket is on the bind pose, not at the origin.
        CHECK(countOf(adapter, "if(!palette)palette=&noPalette;socketModel=") == 1u);
    }

    TEST_CASE("VK-1893 attaching and detaching leave the local transform to the updater's two functions")
    {
        // Tests does not link Core, so the calls are pinned here and what they do above.
        const std::string adapter = compactSource("VFEngine/core/adapters/physics/SocketAdapter.cpp");
        CHECK(countOf(adapter, "animation::SocketAttachmentUpdater::placeOnSocket(child,"
                               "getSocketWorldTransform(parentEntity,socketName));") == 1u);
        for (const char* entity : {"child", "e"})
        {
            INFO(entity);
            const std::string name = std::string("(") + entity + ");";
            CHECK(countOf(adapter, "animation::SocketAttachmentUpdater::releaseInPlace" + name +
                                   "registry.remove<components::SocketAttachmentComponent>" + name) == 1u);
        }
        CHECK(countOf(adapter, "registry.remove<components::SocketAttachmentComponent>(") == 2u);
        CHECK(countOf(adapter, "transform.position=") == 0u);
    }
}
