#include <doctest.h>
#include <components/Components.hpp>
#include <scene/Entity.hpp>
#include <scene/EntityRegistry.hpp>
#include <resource/AssetLifecycleHelpers.hpp>
#include <resource/AssetLifecycleManager.hpp>
#include <resource/AssetTypes.hpp>
#include <asset/AssetDatabase.hpp>
#include <asset/AssetExtensions.hpp>
#include <asset/AssetRef.hpp>
#include <asset/AssetGUID.hpp>
#include <data/EntityConversion.hpp>
#include <events/EventDispatcher.hpp>
#include <events/physics/PhysicsAnimationEvents.hpp>
#include <events/vegetation/GrassEvents.hpp>
#include <impl/components/BillboardComponentService.hpp>
#include <impl/components/DecalComponentService.hpp>
#include <impl/components/MeshComponentService.hpp>
#include <impl/components/PhysicsComponentService.hpp>
#include <impl/components/VFXComponentService.hpp>
#include <impl/components/VFXSequenceComponentService.hpp>
#include <impl/vegetation/VegetationBrushServiceImpl.hpp>
#include <algorithm>
#include <functional>
#include <vector>

// ============================================================
// VK-1438: acquire/releaseEntityAssets must balance the Billboard textureRef and the VFXSequence
// sequenceRef + every trigger.sequenceRef so a prefab instantiate/delete cycle does not leak (or
// prematurely free) those assets. Also pins the .vfVFXSequence -> AssetType mapping the helpers rely
// on. Mirrors test_physics_animation_prefab.cpp:152-181.
// ============================================================

namespace
{
    resource::AssetLifecycleManager& lifecycle()
    {
        return resource::AssetLifecycleManager::instance();
    }

    uint32_t countOf(const asset::AssetRef& ref)
    {
        return lifecycle().getAssetEntry(ref.getGUID()).refCount;
    }

    asset::AssetRef newRef()
    {
        return asset::AssetRef::fromGUID(asset::AssetGUID::generate());
    }

    bool isPendingRelease(const asset::AssetRef& ref)
    {
        return std::ranges::any_of(lifecycle().getPendingReleases(),
                                   [&ref](const resource::AssetEntry& entry) { return entry.guid == ref.getGUID(); });
    }

    // A texture that a palette can name. No file, so nothing is written beside it.
    vegetation::BillboardPaletteEntry paletteEntry(const asset::AssetRef& ref)
    {
        vegetation::BillboardPaletteEntry entry;
        entry.texturePath = "C:/vf-lifecycle-test/" + ref.getGUID().toString() + ".vfImage";
        asset::AssetDatabase::instance().registerAssetWithGUID(ref.getGUID(), entry.texturePath,
                                                               resource::AssetType::Texture);
        return entry;
    }

    struct LivingEntity
    {
        LivingEntity() : entity("LifecycleEntity") {}
        ~LivingEntity()
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            if (registry.valid(entity.getHandle())) registry.destroy(entity.getHandle());
        }
        LivingEntity(const LivingEntity&) = delete;
        LivingEntity& operator=(const LivingEntity&) = delete;

        [[nodiscard]] services::EntityHandle handle() const { return services::internal::toHandle(entity.getHandle()); }

        scene::Entity entity;
    };
}

TEST_SUITE("MediaPrefabLifecycle")
{
    TEST_CASE("VK-1962: the billboard palette counts every entry, hidden ones too")
    {
        LivingEntity terrain;
        const asset::AssetRef shared = newRef();
        const asset::AssetRef hidden = newRef();
        auto& palette = terrain.entity.addComponent<components::GrassComponent>().billboardPalette;
        palette = {paletteEntry(shared), paletteEntry(shared), paletteEntry(hidden), {}};
        palette[2].visible = false;

        resource::acquireEntityAssets(terrain.entity, lifecycle());
        CHECK(countOf(shared) == 2);
        CHECK(countOf(hidden) == 1);
        CHECK(lifecycle().getAssetEntry(shared.getGUID()).type == resource::AssetType::Texture);
        resource::releaseEntityAssets(terrain.entity, lifecycle());
        CHECK(countOf(shared) == 0);
        CHECK(countOf(hidden) == 0);
    }

    TEST_CASE("VK-1962: a deleted entity gives back its retarget map, and not the animator that nobody took")
    {
        LivingEntity holder;
        auto& mesh = holder.entity.addComponent<components::MeshComponent>();
        mesh.animatorRef = newRef();
        mesh.retargetRef = newRef();
        lifecycle().acquire(mesh.animatorRef.getGUID(), resource::AssetType::Animator); // the resource cache's own
        resource::acquireEntityAssets(holder.entity, lifecycle());
        CHECK(countOf(mesh.retargetRef) == 1);
        CHECK(countOf(mesh.animatorRef) == 2);

        // The animator system adds it later, from the mesh's reference.
        holder.entity.addComponent<components::AnimatorComponent>().animatorRef = mesh.animatorRef;
        resource::releaseEntityAssets(holder.entity, lifecycle());
        CHECK(countOf(mesh.retargetRef) == 0);
        CHECK(countOf(mesh.animatorRef) == 1);
        CHECK_FALSE(isPendingRelease(mesh.animatorRef));
    }

    TEST_CASE("VK-1962: an edit moves the references along")
    {
        LivingEntity holder;
        auto& decal = holder.entity.addComponent<components::DecalComponent>();
        const asset::AssetRef kept = newRef();
        const asset::AssetRef old = newRef();
        const asset::AssetRef fresh = newRef();
        decal.albedoTextureRef = kept;
        decal.normalTextureRef = old;
        resource::acquireEntityAssets(holder.entity, lifecycle());

        resource::editEntityAssets(holder.entity, lifecycle(), [&]
        {
            decal.albedoTextureRef = fresh;
            decal.normalTextureRef = {};
            decal.ormTextureRef = kept; // it only changes places
        });
        CHECK(countOf(kept) == 1);
        CHECK_FALSE(isPendingRelease(kept)); // it never counted zero
        CHECK(countOf(old) == 0);
        CHECK(isPendingRelease(old));
        CHECK(countOf(fresh) == 1);
        resource::releaseEntityAssets(holder.entity, lifecycle());
    }

    TEST_CASE("VK-1962: the component services count what they set and remove")
    {
        // Each: set the reference, then remove the component.
        struct Setter
        {
            const char* name;
            std::function<void(services::EntityHandle, const asset::AssetRef&)> set;
            std::function<bool(services::EntityHandle)> remove;
        };
        services::BillboardComponentService billboards(nullptr);
        services::DecalComponentService decals(nullptr);
        services::VFXComponentService effects(nullptr);
        services::VFXSequenceComponentService sequences(nullptr);
        services::MeshComponentService meshes(nullptr);
        services::PhysicsComponentService physics(nullptr);
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.registerCommandHandler<events::physicsAnimation::DestroyPhysicsAnimationCommand>(
            [](const events::physicsAnimation::DestroyPhysicsAnimationCommand&) {});
        const Setter setters[] = {
            {"billboard",
             [&](services::EntityHandle entity, const asset::AssetRef& ref)
             {
                 billboards.addBillboardComponent(entity);
                 services::BillboardData data;
                 data.textureRef = ref;
                 REQUIRE(billboards.setBillboardData(entity, data));
             },
             [&](services::EntityHandle entity) { return billboards.removeBillboardComponent(entity); }},
            {"decal",
             [&](services::EntityHandle entity, const asset::AssetRef& ref)
             {
                 decals.addDecalComponent(entity);
                 services::DecalData data;
                 data.ormTextureRef = ref;
                 REQUIRE(decals.setDecalData(entity, data));
             },
             [&](services::EntityHandle entity) { return decals.removeDecalComponent(entity); }},
            {"vfx",
             [&](services::EntityHandle entity, const asset::AssetRef& ref)
             {
                 services::VFXData data;
                 data.vfxRef = ref;
                 REQUIRE(effects.setVFXData(entity, data));
             },
             [&](services::EntityHandle entity) { return effects.removeVFXComponent(entity); }},
            {"vfx sequence trigger",
             [&](services::EntityHandle entity, const asset::AssetRef& ref)
             {
                 services::VFXSequenceData data;
                 data.triggers.emplace_back().sequenceRef = ref;
                 REQUIRE(sequences.setVFXSequenceData(entity, data));
             },
             [&](services::EntityHandle entity) { return sequences.removeVFXSequenceComponent(entity); }},
            {"mesh",
             [&](services::EntityHandle entity, const asset::AssetRef& ref)
             {
                 services::MeshData data;
                 data.meshRef = ref;
                 REQUIRE(meshes.setMeshData(entity, data));
             },
             [&](services::EntityHandle entity) { return meshes.removeMeshComponent(entity); }},
            {"physics animation",
             [&](services::EntityHandle entity, const asset::AssetRef& ref)
             {
                 services::PhysicsAnimationComponentData data;
                 data.physicsAnimationRef = ref;
                 REQUIRE(physics.setPhysicsAnimationData(entity, data));
             },
             [&](services::EntityHandle entity) { return physics.removePhysicsAnimationComponent(entity); }},
        };
        for (const Setter& setter : setters)
        {
            CAPTURE(setter.name);
            const asset::AssetRef first = newRef();
            const asset::AssetRef second = newRef();
            for (const asset::AssetRef& ref : {first, second}) // somebody else's
                lifecycle().acquire(ref.getGUID(), resource::AssetType::Texture);

            LivingEntity removed;
            setter.set(removed.handle(), first);
            setter.set(removed.handle(), first); // as every other edit in the inspector does
            CHECK(countOf(first) == 2);
            setter.set(removed.handle(), second);
            CHECK(countOf(first) == 1);
            CHECK(countOf(second) == 2);
            CHECK(setter.remove(removed.handle()));
            CHECK(countOf(second) == 1);

            LivingEntity deleted;
            setter.set(deleted.handle(), first);
            resource::releaseEntityAssets(deleted.entity, lifecycle());
            CHECK(countOf(first) == 1);
        }
        dispatcher.clear();
    }

    TEST_CASE("VK-1962: the palette command counts its textures")
    {
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.clear();
        {
            services::VegetationBrushServiceImpl brush;
            brush.registerEventHandlers();
            LivingEntity terrain;
            terrain.entity.addComponent<components::GrassComponent>();
            const asset::AssetRef first = newRef();
            const asset::AssetRef second = newRef();

            events::vegetation::SetBillboardPaletteCommand palette;
            palette.entries = {paletteEntry(first)};
            dispatcher.execute(palette);
            CHECK(countOf(first) == 1);
            palette.entries = {paletteEntry(second), paletteEntry(first)};
            dispatcher.execute(palette);
            CHECK(countOf(first) == 1);
            CHECK(countOf(second) == 1);
            palette.entries.clear();
            dispatcher.execute(palette);
            CHECK(countOf(first) == 0);
            CHECK(countOf(second) == 0);
        }
        dispatcher.clear();
    }

    TEST_CASE("AssetExtensions: .vfVFXSequence maps to VFXSequence")
    {
        CHECK(asset::extensions::typeForExtension(".vfvfxsequence") == resource::AssetType::VFXSequence);
        // case-insensitive
        CHECK(asset::extensions::typeForExtension(".vfVFXSequence") == resource::AssetType::VFXSequence);
        CHECK(asset::extensions::isAssetExtension(".vfvfxsequence"));
    }

    TEST_CASE("acquire/releaseEntityAssets balances the Billboard textureRef refcount")
    {
        auto& mgr = resource::AssetLifecycleManager::instance();

        scene::Entity entity("BillboardLifecycle");
        auto& bb = entity.addComponent<components::BillboardComponent>();
        bb.textureRef = asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        const asset::AssetGUID guid = bb.textureRef.getGUID();
        REQUIRE(bb.textureRef.isValid());

        const uint32_t before = mgr.getAssetEntry(guid).refCount;

        resource::acquireEntityAssets(entity, mgr);
        CHECK(mgr.getAssetEntry(guid).refCount == before + 1);

        resource::releaseEntityAssets(entity, mgr);
        CHECK(mgr.getAssetEntry(guid).refCount == before);

        scene::EntityRegistry::getRegistry().destroy(entity.getHandle());
    }

    TEST_CASE("acquire/releaseEntityAssets balances VFXSequence sequenceRef and every trigger ref")
    {
        auto& mgr = resource::AssetLifecycleManager::instance();

        scene::Entity entity("SeqLifecycle");
        auto& seq = entity.addComponent<components::VFXSequenceComponent>();
        seq.sequenceRef = asset::AssetRef::fromGUID(asset::AssetGUID::generate());

        components::VFXSequenceTrigger t0;
        t0.sequenceRef = asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        seq.triggers.push_back(t0);
        components::VFXSequenceTrigger t1;
        t1.sequenceRef = asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        seq.triggers.push_back(t1);

        const asset::AssetGUID mainGuid = seq.sequenceRef.getGUID();
        const asset::AssetGUID trig0 = seq.triggers[0].sequenceRef.getGUID();
        const asset::AssetGUID trig1 = seq.triggers[1].sequenceRef.getGUID();

        const uint32_t bMain = mgr.getAssetEntry(mainGuid).refCount;
        const uint32_t bT0 = mgr.getAssetEntry(trig0).refCount;
        const uint32_t bT1 = mgr.getAssetEntry(trig1).refCount;

        resource::acquireEntityAssets(entity, mgr);
        CHECK(mgr.getAssetEntry(mainGuid).refCount == bMain + 1);
        CHECK(mgr.getAssetEntry(trig0).refCount == bT0 + 1);
        CHECK(mgr.getAssetEntry(trig1).refCount == bT1 + 1);

        resource::releaseEntityAssets(entity, mgr);
        CHECK(mgr.getAssetEntry(mainGuid).refCount == bMain);
        CHECK(mgr.getAssetEntry(trig0).refCount == bT0);
        CHECK(mgr.getAssetEntry(trig1).refCount == bT1);

        scene::EntityRegistry::getRegistry().destroy(entity.getHandle());
    }
}
