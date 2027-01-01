#pragma once
#include "SerializationExport.hpp"
#include <string_view>
#include <optional>
#include <span>
#include <vector>
#include <nlohmann/json.hpp>
#include "../scene/Entity.hpp"
#include "../scene/EntityReference.hpp"

namespace scene {
	class SceneGraphSystem;
}

namespace serialization
{
	using json = nlohmann::json;

	class VF_SERIALIZATION_API PrefabSerialization
	{
	public:
		static bool savePrefab(const scene::Entity& entity, std::string_view filename);
		
		static std::optional<scene::Entity> loadPrefab(
			std::string_view filename,
			scene::Entity& parent,
			scene::SceneGraphSystem& sceneGraph
		);
		
		static bool validatePrefab(std::string_view filename);

		// VK-1963: a prefab file has no ids, because each instance gets new ones. A copy inside the scene keeps them, so
		// that references find their targets, in the copied group and outside.
		enum class EntityIds { Drop, Keep };

		// Entity-tree JSON (same format as the prefab "root" payload) — used for
		// editor copy/paste of entity subtrees in addition to prefab files.
		static json serializeEntityTree(const scene::Entity& entity, EntityIds ids = EntityIds::Drop);
		static scene::Entity deserializeEntityTree(
			const json& entityJson,
			scene::Entity& parent,
			scene::SceneGraphSystem& sceneGraph
		);
		// As one group: references between the trees point at the new entities. Returns the new roots. EntityIds::Keep
		// brings deleted entities back: each one takes the uuid in its json, unless a living entity has it.
		static std::vector<scene::Entity> deserializeEntityTrees(
			std::span<const json> trees,
			scene::Entity& parent,
			scene::SceneGraphSystem& sceneGraph,
			EntityIds ids = EntityIds::Drop
		);

	private:
		static scene::Entity createEntityTree(
			const json& entityJson,
			scene::Entity& parent,
			scene::SceneGraphSystem& sceneGraph,
			EntityIds ids,
			std::vector<entt::entity>& created,
			scene::CopiedEntities& copies
		);

		static json serializeEntityTreeComponents(const scene::Entity& entity);
		static void serializeRenderComponents(const scene::Entity& entity, json& out);
		static void serializePhysicsAndEffectComponents(const scene::Entity& entity, json& out);
		static void serializeUIComponents(const scene::Entity& entity, json& out);

		static void deserializeComponents(const json& componentsJson, scene::Entity& entity);
		static void deserializeRenderingComponents(const json& componentsJson, scene::Entity& entity);
		static void deserializeSceneComponents(const json& componentsJson, scene::Entity& entity);
		static void deserializeMediaComponents(const json& componentsJson, scene::Entity& entity);
		static void deserializeLightComponents(const json& componentsJson, scene::Entity& entity);
		static void deserializeUIComponents(const json& componentsJson, scene::Entity& entity);

		static std::optional<json> parsePrefabJson(std::string_view filename);
	};
}
