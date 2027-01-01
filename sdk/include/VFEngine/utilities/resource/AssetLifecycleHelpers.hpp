#pragma once

#include "AssetLifecycleManager.hpp"
#include "AssetTypes.hpp"
#include "../scene/Entity.hpp"
#include "../components/Components.hpp"
#include <asset/AssetRef.hpp>
#include <utility>
#include <vector>

namespace resource {

	// Every asset that the entity's components keep loaded: visit(guid, type). The only list of them.
	// AnimatorComponent is not in it: the animator system fills it from the MeshComponent, whose reference counts.
	template <typename Visit>
	void forEachEntityAsset(const scene::Entity& entity, Visit&& visit)
	{
		const auto& registry = scene::EntityRegistry::getRegistry();
		const entt::entity handle = entity.getHandle();
		if (!registry.valid(handle)) return;

		const auto each = [&visit](const asset::AssetRef& ref, AssetType type)
		{
			if (ref.isValid()) visit(ref.getGUID(), type);
		};

		if (const auto* mesh = registry.try_get<components::MeshComponent>(handle))
		{
			each(mesh->meshRef, AssetType::Mesh);
			each(mesh->animatorRef, AssetType::Animator);
			each(mesh->retargetRef, AssetType::RetargetMap);
		}

		if (const auto* material = registry.try_get<components::MaterialComponent>(handle))
		{
			each(material->defaultMaterialRef, AssetType::Material);
			for (const auto& [name, ref] : material->subMeshMaterials) each(ref, AssetType::Material);
		}

		// VK-1520: the variant clips are playable too, so they must be kept loaded.
		const auto eachClip = [&each](const auto& audio)
		{
			each(audio.audioRef, AssetType::Audio);
			for (const auto& variant : audio.clipVariants) each(variant, AssetType::Audio);
		};
		if (const auto* audio = registry.try_get<components::AudioSource2DComponent>(handle)) eachClip(*audio);
		if (const auto* audio = registry.try_get<components::AudioSource3DComponent>(handle)) eachClip(*audio);

		if (const auto* vfx = registry.try_get<components::VFXComponent>(handle)) each(vfx->vfxRef, AssetType::VFX);

		if (const auto* sequence = registry.try_get<components::VFXSequenceComponent>(handle))
		{
			each(sequence->sequenceRef, AssetType::VFXSequence);
			for (const auto& trigger : sequence->triggers) each(trigger.sequenceRef, AssetType::VFXSequence);
		}

		if (const auto* billboard = registry.try_get<components::BillboardComponent>(handle))
			each(billboard->textureRef, AssetType::Texture);

		// Hidden entries too: the user can show them at any time.
		if (const auto* grass = registry.try_get<components::GrassComponent>(handle))
			for (const auto& entry : grass->billboardPalette)
				each(asset::AssetRef::fromPath(entry.texturePath), AssetType::Texture);

		if (const auto* decal = registry.try_get<components::DecalComponent>(handle))
		{
			each(decal->albedoTextureRef, AssetType::Texture);
			each(decal->normalTextureRef, AssetType::Texture);
			each(decal->ormTextureRef, AssetType::Texture);
		}

		if (const auto* physics = registry.try_get<components::PhysicsAnimationComponent>(handle))
			each(physics->physicsAnimationRef, AssetType::PhysicsShape);

		if (const auto* terrain = registry.try_get<components::TerrainComponent>(handle))
			each(terrain->terrainMaterialRef, AssetType::TerrainMaterial);
	}

	inline void acquireEntityAssets(const scene::Entity& entity, AssetLifecycleManager& lifecycle)
	{
		forEachEntityAsset(entity, [&lifecycle](const asset::AssetGUID& guid, AssetType type) { lifecycle.acquire(guid, type); });
	}

	inline void releaseEntityAssets(const scene::Entity& entity, AssetLifecycleManager& lifecycle)
	{
		forEachEntityAsset(entity, [&lifecycle](const asset::AssetGUID& guid, AssetType) { lifecycle.release(guid); });
	}

	// Runs an edit of the entity's components and moves its references along. The new ones first: an asset that both
	// sides name never counts zero.
	template <typename Edit>
	void editEntityAssets(const scene::Entity& entity, AssetLifecycleManager& lifecycle, Edit&& edit)
	{
		std::vector<asset::AssetGUID> before;
		forEachEntityAsset(entity, [&before](const asset::AssetGUID& guid, AssetType) { before.push_back(guid); });
		std::forward<Edit>(edit)();
		acquireEntityAssets(entity, lifecycle);
		for (const asset::AssetGUID& guid : before) lifecycle.release(guid);
	}
}
