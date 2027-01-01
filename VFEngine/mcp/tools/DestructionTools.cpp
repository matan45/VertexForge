#include "CoreTools.hpp"
#include "DestructionToolSupport.hpp"
#include "EnvironmentToolSupport.hpp"
#include "SettingsTable.hpp"
#include "ToolHelpers.hpp"

#include "events/EventDispatcher.hpp"
#include "events/destruction/DestructionEvents.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

// VK-1844: destruction_damage, destruction_trigger, destruction_explode and destruction_get_state. All run on the main
// thread. The first three are what a script does in Play (Destruction.damage, trigger, explode), so they only work
// there: in Edit mode a break would delete the authored entity.
namespace mcp::tools
{
    namespace
    {
        using namespace destructiontool;

        constexpr double maxCoordinate = 1.0e6;   // metres
        constexpr double maxDamage = 1.0e6;
        constexpr double maxForce = 10000.0;
        constexpr double maxRadius = 1000.0;      // metres
        constexpr double maxUpwardBias = 10.0;
        constexpr int64_t maxListed = 1000;
        constexpr int64_t defaultListed = 100;

        constexpr std::string_view breakInEditMode =
            "In Edit mode it would delete the authored entity, and no piece would ever spawn";

        float numberArg(const ArgReader& reader, const char* name, double min, double max, float fallback)
        {
            return reader.has(name) ? env::requireFloat(reader.raw(name), min, max, name) : fallback;
        }

        float positiveArg(const ArgReader& reader, const char* name, double max, float fallback)
        {
            const float value = numberArg(reader, name, 0.0, max, fallback);
            if (value <= 0.0f)
            {
                throw ArgError("'" + std::string(name) + "' must be above 0");
            }
            return value;
        }

        glm::vec3 pointArg(const ArgReader& reader, const char* name, const glm::vec3& fallback)
        {
            return reader.has(name) ? env::requireVec3(reader.raw(name), -maxCoordinate, maxCoordinate, name) : fallback;
        }

        nlohmann::json positiveSchema(std::string description, double max)
        {
            return {{"type", "number"}, {"exclusiveMinimum", 0}, {"maximum", max}, {"description", std::move(description)}};
        }

        nlohmann::json hitPointSchema()
        {
            return schema::vec3("World position of the hit, where its effects play (default: the entity's position)");
        }

        nlohmann::json directionSchema()
        {
            return schema::vec3("World direction the pieces fly, any length (default [0,0,0] = up)");
        }

        // What one action did to the spawn queue: only the update of a frame takes pieces out of it.
        struct QueuedPieces
        {
            uint32_t queued = 0;
            uint32_t dropped = 0;
            uint32_t queueLength = 0;
        };

        QueuedPieces queuedSince(const services::DestructionStateData& before)
        {
            const services::DestructionStateData after = readState(false, false);
            QueuedPieces pieces;
            pieces.queueLength = after.spawnQueueLength;
            pieces.queued = after.spawnQueueLength - std::min(before.spawnQueueLength, after.spawnQueueLength);
            pieces.dropped = after.droppedSpawns - std::min(before.droppedSpawns, after.droppedSpawns);
            return pieces;
        }

        // About how fast the pieces start, m/s: each gets an impulse of about `force` and its share of the mass.
        nlohmann::json launchSpeed(const DestructibleData& data, float force, uint32_t maxFragmentsPerEntity)
        {
            const uint32_t pieces = spawnedPieces(data, maxFragmentsPerEntity);
            if (pieces == 0 || !(data.fragmentMassTotal > 0.0f))
            {
                return nullptr;
            }
            return env::floatJson(force * static_cast<float>(pieces) / data.fragmentMassTotal);
        }

        void addNote(std::string& notes, const std::string& note)
        {
            notes += (notes.empty() ? "" : " ") + note + ".";
        }

        // Why fewer pieces than expected will appear, or not yet.
        std::string breakNotes(const DestructibleData& data, const QueuedPieces& pieces, uint32_t maxQueued, bool paused)
        {
            std::string notes;
            if (!data.fractureAssetRef.isValid())
            {
                addNote(notes, "It has no fracture mesh, so it broke without pieces (destruction_fracture_mesh makes one)");
            }
            if (pieces.dropped > 0)
            {
                addNote(notes, std::to_string(pieces.dropped) + " piece(s) are lost: the spawn queue holds at most " +
                                   std::to_string(maxQueued));
            }
            if (paused && pieces.queued > 0)
            {
                addNote(notes, "Play is paused: the pieces spawn with play_step, or after play_pause {paused:false}");
            }
            return notes;
        }

        void addNotes(nlohmann::json& out, std::string notes)
        {
            if (!notes.empty())
            {
                out["note"] = std::move(notes);
            }
        }

        // ------------------------------------------------------------------
        // destruction_damage
        // ------------------------------------------------------------------

        ToolResult damage(const nlohmann::json& args)
        {
            env::rejectUnknownArgs(args, {"entity", "amount", "damageType", "point", "direction"}, "destruction_damage");
            if (const std::optional<std::string> blocked =
                    playBlocker("destruction_damage", "damage an entity", breakInEditMode))
            {
                return ToolResult::error(*blocked);
            }

            const ArgReader reader(args);
            const Target target = requireTarget(reader);
            const services::EntityHandle entity = target.entity.handle;
            reader.raw("amount"); // required
            const float amount = positiveArg(reader, "amount", maxDamage, 0.0f);
            const ::components::DamageType type = damageTypeArg(reader, "damageType", ::components::DamageType::Any);

            events::destruction::ApplyDamageCommand command;
            command.entity = entity;
            command.amount = amount;
            command.damageType = type;
            command.impactPoint = pointArg(reader, "point", target.entity.worldTransform.position);
            command.impactDirection = pointArg(reader, "direction", glm::vec3(0.0f));

            const services::DestructionStateData before = readState(false, false);
            const float healthBefore = currentHealth(entity);
            const bool applied = passesFilter(target.data.damageFilter, type);
            events::EventDispatcher::instance().execute(command);

            const bool destroyed = !findEntity(entity).has_value() || isDestroyed(entity);
            const float healthAfter = destroyed ? std::max(0.0f, healthBefore - amount) : currentHealth(entity);
            const QueuedPieces pieces = queuedSince(before);
            const bool paused = isPaused();

            nlohmann::json out{
                {"entity", entityId(entity)},
                {"name", target.entity.name},
                {"applied", applied},
                {"damageType", damageTypeName(type)},
                {"healthBefore", env::floatJson(healthBefore)},
                {"healthAfter", env::floatJson(healthAfter)},
                {"maxHealth", env::floatJson(target.data.maxHealth)},
                {"destroyed", destroyed},
                {"fragmentsQueued", pieces.queued},
                {"fragmentsDropped", pieces.dropped},
                {"launchSpeed", destroyed ? launchSpeed(target.data, amount, before.budgets.maxFragmentsPerEntity)
                                          : nlohmann::json(nullptr)},
                {"paused", paused}
            };

            std::string summary;
            if (!applied)
            {
                const std::string filter(damageTypeName(target.data.damageFilter));
                addNotes(out, "Its damageFilter is " + filter + ", so " + std::string(damageTypeName(type)) +
                                  " damage is ignored. Use damageType " + filter + " or Any.");
                summary = describe(target.entity) + " ignored the damage.";
            }
            else if (destroyed)
            {
                addNotes(out, breakNotes(target.data, pieces, before.budgets.maxQueuedSpawns, paused));
                summary = describe(target.entity) + " broke: " + std::to_string(pieces.queued) + " piece(s) queued.";
            }
            else
            {
                summary = describe(target.entity) + " has " + env::floatJson(healthAfter).dump() + " of " +
                          env::floatJson(target.data.maxHealth).dump() + " health left.";
            }
            return reply(std::move(out), std::move(summary));
        }

        void registerDamage(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "destruction_damage";
            tool.title = "Damage destructible";
            tool.description =
                "Play mode only: damage an entity's Destructible as a hit would (damage filter, effects, propagation). At "
                "or below its destructionThreshold it breaks: the entity is deleted and its pieces are queued (5 spawn per "
                "frame). The pieces are launched with force = amount, about amount * pieces / fragmentMassTotal m/s, so use "
                "destruction_trigger to choose the force. Poll destruction_get_state for the pieces. Not undoable "
                "(play_stop restores the scene). Returns {entity, name, applied (false: its damageFilter ignored it), "
                "damageType, healthBefore, healthAfter, maxHealth, destroyed, fragmentsQueued, fragmentsDropped (lost to a "
                "full queue), launchSpeed (m/s, null unless it broke into pieces), paused, note?}.";
            tool.inputSchema = closedObject({
                {"entity", schema::entity("The entity with the Destructible component")},
                {"amount", positiveSchema("Health to take", maxDamage)},
                {"damageType", schema::enumString("Kind of damage (default Any, which every filter lets through)",
                                                  damageTypeValues())},
                {"point", hitPointSchema()},
                {"direction", directionSchema()}
            }, {"entity", "amount"});
            tool.destructive = true;
            tool.handler = &damage;
            registry.add(std::move(tool));
        }

        // ------------------------------------------------------------------
        // destruction_trigger
        // ------------------------------------------------------------------

        ToolResult trigger(const nlohmann::json& args)
        {
            env::rejectUnknownArgs(args, {"entity", "point", "direction", "force"}, "destruction_trigger");
            if (const std::optional<std::string> blocked =
                    playBlocker("destruction_trigger", "break an entity", breakInEditMode))
            {
                return ToolResult::error(*blocked);
            }

            const ArgReader reader(args);
            const Target target = requireTarget(reader);
            events::destruction::TriggerDestructionCommand command;
            command.entity = target.entity.handle;
            command.impactPoint = pointArg(reader, "point", target.entity.worldTransform.position);
            command.impactDirection = pointArg(reader, "direction", glm::vec3(0.0f));
            command.force = numberArg(reader, "force", 0.0, maxForce, command.force);

            const services::DestructionStateData before = readState(false, false);
            events::EventDispatcher::instance().execute(command);
            const QueuedPieces pieces = queuedSince(before);
            const bool paused = isPaused();

            nlohmann::json out{
                {"entity", entityId(target.entity.handle)},
                {"name", target.entity.name},
                {"fractureAsset", assetJson(target.data.fractureAssetRef)},
                {"fragmentsQueued", pieces.queued},
                {"fragmentsDropped", pieces.dropped},
                {"spawnQueueLength", pieces.queueLength},
                {"launchSpeed", launchSpeed(target.data, command.force, before.budgets.maxFragmentsPerEntity)},
                {"paused", paused}
            };
            addNotes(out, breakNotes(target.data, pieces, before.budgets.maxQueuedSpawns, paused));
            return reply(std::move(out),
                         describe(target.entity) + " broke: " + std::to_string(pieces.queued) +
                             " piece(s) queued. destruction_get_state {source: " +
                             std::to_string(toId(target.entity.handle)) + "} lists them.");
        }

        void registerTrigger(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "destruction_trigger";
            tool.title = "Break destructible";
            tool.description =
                "Play mode only: break an entity's Destructible now, whatever its health. The entity (and its children) is "
                "deleted and its pieces are queued: they appear over the next frames (5 per frame), so call "
                "destruction_get_state after a moment, or play_pause + play_step to look at them step by step. launchSpeed "
                "in the reply is about force * pieces / fragmentMassTotal in m/s: with 1 kg in 10 pieces, force 0.3 gives "
                "3 m/s and the default 10 throws them out of sight. A piece fades fragmentLifetime seconds after it comes "
                "to rest (after 30 s if it never does), then is kept (Pooled) for the next object with the same fracture "
                "mesh. Not undoable (play_stop restores the scene). Returns {entity, name, fractureAsset, fragmentsQueued, fragmentsDropped (lost to a "
                "full queue), spawnQueueLength, launchSpeed (null without pieces), paused, note?}.";
            tool.inputSchema = closedObject({
                {"entity", schema::entity("The entity with the Destructible component")},
                {"point", hitPointSchema()},
                {"direction", directionSchema()},
                {"force", schema::numberRange("About the impulse each piece gets, kg m/s (default 10)", 0.0, maxForce)}
            }, {"entity"});
            tool.destructive = true;
            tool.handler = &trigger;
            registry.add(std::move(tool));
        }

        // ------------------------------------------------------------------
        // destruction_explode
        // ------------------------------------------------------------------

        ToolResult explode(const nlohmann::json& args)
        {
            env::rejectUnknownArgs(args, {"center", "radius", "damage", "force", "damageType", "upwardBias"},
                                   "destruction_explode");
            if (const std::optional<std::string> blocked =
                    playBlocker("destruction_explode", "set off an explosion", "Nothing explodes in Edit mode"))
            {
                return ToolResult::error(*blocked);
            }

            const ArgReader reader(args);
            events::destruction::ExplosionDamageCommand command;
            command.center = env::requireVec3(reader.raw("center"), -maxCoordinate, maxCoordinate, "center");
            command.radius = positiveArg(reader, "radius", maxRadius, command.radius);
            command.damage = numberArg(reader, "damage", 0.0, maxDamage, command.damage);
            command.force = numberArg(reader, "force", 0.0, maxForce, command.force);
            command.damageType = damageTypeArg(reader, "damageType", command.damageType);
            command.upwardBias = numberArg(reader, "upwardBias", 0.0, maxUpwardBias, command.upwardBias);

            const bool queued = events::EventDispatcher::instance().execute(command);
            const services::DestructionStateData after = readState(false, false);
            if (!queued)
            {
                return ToolResult::error("The explosion queue is full (" + std::to_string(after.budgets.maxQueuedExplosions) +
                                         "): the engine works through up to 4 per frame while Play runs, so resume Play "
                                         "or call play_step, then try again");
            }

            const bool paused = isPaused();
            nlohmann::json out{
                {"queued", true},
                {"center", env::vec3Json(command.center)},
                {"radius", env::floatJson(command.radius)},
                {"damage", env::floatJson(command.damage)},
                {"force", env::floatJson(command.force)},
                {"damageType", damageTypeName(command.damageType)},
                {"upwardBias", env::floatJson(command.upwardBias)},
                {"queuedExplosions", after.queuedExplosions},
                {"paused", paused}
            };
            if (paused)
            {
                out["note"] = "Play is paused: it goes off with play_step, or after play_pause {paused:false}.";
            }
            return reply(std::move(out), paused ? "Explosion queued; it goes off when Play runs on."
                                                : "Explosion queued for the next frame.");
        }

        void registerExplode(ToolRegistry& registry)
        {
            const events::destruction::ExplosionDamageCommand defaults;
            const auto withDefault = [](const std::string& text, float value)
            {
                return text + " (default " + env::floatJson(value).dump() + ")";
            };

            ToolDef tool;
            tool.name = "destruction_explode";
            tool.title = "Explosion";
            tool.description =
                "Play mode only: an explosion at a world position. On the next frame it damages every Destructible within "
                "radius (full at the centre, falling to 0 at the edge; measured to the entity's position) and pushes every "
                "rigid body there, debris included. Queued, so it does nothing while Play is paused. See "
                "destruction_get_state for the result. Not undoable (play_stop restores the scene). Returns {queued, "
                "center, radius, damage, force, damageType, upwardBias, queuedExplosions, paused, note?}.";
            tool.inputSchema = closedObject({
                {"center", schema::vec3("World position [x,y,z]")},
                {"radius", positiveSchema(withDefault("Metres", defaults.radius), maxRadius)},
                {"damage", schema::numberRange(withDefault("Damage at the centre", defaults.damage), 0.0, maxDamage)},
                {"force", schema::numberRange(withDefault("Impulse on a rigid body at the centre, kg m/s", defaults.force),
                                              0.0, maxForce)},
                {"damageType", schema::enumString("Kind of damage (default " +
                                                      std::string(damageTypeName(defaults.damageType)) + ")",
                                                  damageTypeValues())},
                {"upwardBias", schema::numberRange(withDefault("Extra upward push, a share of the force",
                                                               defaults.upwardBias), 0.0, maxUpwardBias)}
            }, {"center"});
            tool.destructive = true;
            tool.handler = &explode;
            registry.add(std::move(tool));
        }

        // ------------------------------------------------------------------
        // destruction_get_state
        // ------------------------------------------------------------------

        // Project-relative asset paths: many pieces share a few assets, and each lookup reads the disk.
        class AssetPaths
        {
        public:
            const nlohmann::json& of(const asset::AssetRef& ref)
            {
                const uint64_t key = ref.getGUID().getValue();
                auto it = known.find(key);
                if (it == known.end())
                {
                    it = known.emplace(key, assetJson(ref)).first;
                }
                return it->second;
            }

        private:
            std::unordered_map<uint64_t, nlohmann::json> known;
        };

        nlohmann::json nameJson(const std::string& name)
        {
            return name.empty() ? nlohmann::json(nullptr) : nlohmann::json(name);
        }

        nlohmann::json budgetsJson(const services::DestructionBudgets& budgets)
        {
            return {
                {"maxActiveFragments", budgets.maxActiveFragments},
                {"maxSpawnsPerFrame", budgets.maxSpawnsPerFrame},
                {"maxQueuedSpawns", budgets.maxQueuedSpawns},
                {"maxPooledFragments", budgets.maxPooledFragments},
                {"maxFragmentsPerEntity", budgets.maxFragmentsPerEntity},
                {"maxQueuedExplosions", budgets.maxQueuedExplosions},
                {"fadeOutSeconds", env::floatJson(budgets.fadeOutSeconds)}
            };
        }

        nlohmann::json destructibleJson(const services::DestructibleState& destructible, AssetPaths& assets)
        {
            return {
                {"entity", entityId(destructible.entity)},
                {"name", destructible.name},
                {"health", env::floatJson(destructible.currentHealth)},
                {"maxHealth", env::floatJson(destructible.maxHealth)},
                {"destructionThreshold", env::floatJson(destructible.destructionThreshold)},
                {"destroyed", destructible.isDestroyed},
                {"fractureAsset", assets.of(destructible.fractureAssetRef)},
                {"maxFragments", destructible.maxFragments}
            };
        }

        nlohmann::json fragmentJson(const services::FragmentStateInfo& fragment, AssetPaths& assets)
        {
            return {
                {"entity", entityId(fragment.entity)},
                {"name", fragment.name},
                {"source", sourceIdJson(fragment.sourceEntityId)},
                {"sourceName", nameJson(fragment.sourceName)},
                {"fragmentIndex", fragment.fragmentIndex},
                {"state", fragmentStateName(fragment.state)},
                {"mesh", assets.of(fragment.meshRef)},
                {"submesh", fragment.submeshIndex},
                {"material", assets.of(fragment.materialRef)},
                {"spawnFrame", fragment.spawnFrame},
                {"age", env::floatJson(fragment.elapsed)},
                {"restSeconds", env::floatJson(fragment.sleepTime)},
                {"lifetime", env::floatJson(fragment.lifetime)},
                {"fadeProgress", env::floatJson(fragment.fadeProgress)},
                {"distanceToCamera", env::floatJson(fragment.distanceToCamera)},
                {"position", env::vec3Json(fragment.position)}
            };
        }

        bool isPooled(const services::FragmentStateInfo& fragment)
        {
            return fragment.state == ::components::FragmentState::Pooled;
        }

        // The pieces in the scene first, the latest break on top, each break in the order of its pieces.
        bool listedBefore(const services::FragmentStateInfo& a, const services::FragmentStateInfo& b)
        {
            return std::tuple(isPooled(a), ~a.spawnFrame, a.sourceEntityId, a.fragmentIndex, a.entity.id) <
                   std::tuple(isPooled(b), ~b.spawnFrame, b.sourceEntityId, b.fragmentIndex, b.entity.id);
        }

        nlohmann::json countsJson(const std::vector<services::FragmentStateInfo>& fragments)
        {
            const auto countOf = [&fragments](::components::FragmentState state)
            {
                return std::count_if(fragments.begin(), fragments.end(),
                                     [state](const services::FragmentStateInfo& f) { return f.state == state; });
            };
            return {
                {"active", countOf(::components::FragmentState::Active)},
                {"sleeping", countOf(::components::FragmentState::Sleeping)},
                {"fadingOut", countOf(::components::FragmentState::FadingOut)},
                {"pooled", countOf(::components::FragmentState::Pooled)}
            };
        }

        nlohmann::json poolsJson(const std::vector<services::FragmentStateInfo>& fragments, AssetPaths& assets)
        {
            std::map<nlohmann::json, uint32_t> pooled;
            for (const services::FragmentStateInfo& fragment : fragments)
            {
                if (isPooled(fragment))
                {
                    ++pooled[assets.of(fragment.meshRef)];
                }
            }
            nlohmann::json out = nlohmann::json::array();
            for (const auto& [fractureAsset, count] : pooled)
            {
                out.push_back({{"fractureAsset", fractureAsset}, {"pooled", count}});
            }
            return out;
        }

        nlohmann::json spawnQueueJson(const services::DestructionStateData& state)
        {
            nlohmann::json sources = nlohmann::json::array();
            for (const services::QueuedSourceState& queued : state.queuedSources)
            {
                sources.push_back({
                    {"source", sourceIdJson(queued.sourceEntityId)},
                    {"sourceName", nameJson(queued.sourceName)},
                    {"queued", queued.queued}
                });
            }
            return {
                {"length", state.spawnQueueLength},
                {"dropped", state.droppedSpawns},
                {"sources", std::move(sources)}
            };
        }

        ToolResult getState(const nlohmann::json& args)
        {
            env::rejectUnknownArgs(args, {"source", "max", "includePooled"}, "destruction_get_state");
            const ArgReader reader(args);
            const std::optional<uint32_t> source = reader.optEntity("source");
            const auto max = static_cast<std::size_t>(reader.optIntInRange("max", 1, maxListed, defaultListed));
            const bool includePooled = reader.optBool("includePooled", true);

            services::DestructionStateData state = readState(true, true);
            const bool playing = isPlaying();
            AssetPaths assets;
            const nlohmann::json counts = countsJson(state.fragments);
            nlohmann::json pools = poolsJson(state.fragments, assets);

            std::sort(state.destructibles.begin(), state.destructibles.end(),
                      [](const services::DestructibleState& a, const services::DestructibleState& b)
                      { return a.entity < b.entity; });
            nlohmann::json destructibles = nlohmann::json::array();
            for (std::size_t i = 0; i < std::min(max, state.destructibles.size()); ++i)
            {
                destructibles.push_back(destructibleJson(state.destructibles[i], assets));
            }

            std::erase_if(state.fragments, [source, includePooled](const services::FragmentStateInfo& fragment)
            {
                return (!includePooled && isPooled(fragment)) ||
                       (source.has_value() && fragment.sourceEntityId != *source);
            });
            std::sort(state.fragments.begin(), state.fragments.end(), &listedBefore);
            nlohmann::json fragments = nlohmann::json::array();
            for (std::size_t i = 0; i < std::min(max, state.fragments.size()); ++i)
            {
                fragments.push_back(fragmentJson(state.fragments[i], assets));
            }

            std::string summary = std::to_string(state.destructibles.size()) + " Destructible(s), " +
                                  std::to_string(state.fragments.size()) + " piece(s)" +
                                  (source.has_value() ? " of entity " + std::to_string(*source) : std::string()) + ", " +
                                  std::to_string(state.spawnQueueLength) + " waiting to spawn.";
            if (!playing)
            {
                summary += " Edit mode: nothing breaks until play_start.";
            }
            return reply({
                {"playing", playing},
                {"paused", isPaused()},
                {"frame", state.frame},
                {"camera", state.cameraPosition.has_value() ? env::vec3Json(*state.cameraPosition)
                                                            : nlohmann::json(nullptr)},
                {"budgets", budgetsJson(state.budgets)},
                {"counts", counts},
                {"spawnQueue", spawnQueueJson(state)},
                {"queuedExplosions", state.queuedExplosions},
                {"queuedPropagations", state.queuedPropagations},
                {"pools", std::move(pools)},
                {"destructibles", std::move(destructibles)},
                {"destructibleCount", state.destructibles.size()},
                {"destructiblesTruncated", state.destructibles.size() > max},
                {"fragments", std::move(fragments)},
                {"fragmentCount", state.fragments.size()},
                {"fragmentsTruncated", state.fragments.size() > max}
            }, std::move(summary));
        }

        void registerGetState(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "destruction_get_state";
            tool.title = "Destruction state";
            tool.description =
                "Destructible objects and their debris: every Destructible with its health and maxFragments (0 = every "
                "piece of its fracture mesh), every piece with the entity it came from, its piece index, mesh, material "
                "and state (Active = moving, Sleeping = at rest and counting "
                "down fragmentLifetime, FadingOut, Pooled = hidden, waiting for reuse), the pool per fracture mesh, the "
                "spawn queue and the budgets. 'source' lists only the pieces of one broken entity (the id passed to "
                "destruction_trigger; the entity itself no longer exists). Outside Play there is no debris. Returns "
                "{playing, paused, frame, camera (null until a frame was drawn), budgets, counts and pools (always of all "
                "pieces), spawnQueue {length, dropped (lost to a full queue since play_start), sources}, queuedExplosions, "
                "queuedPropagations, destructibles, destructibleCount, destructiblesTruncated, fragments (newest break "
                "first, Pooled last), fragmentCount, fragmentsTruncated}. spawnFrame counts like frame; age, restSeconds "
                "and lifetime are seconds.";
            tool.inputSchema = closedObject({
                {"source", schema::entity("Only the pieces of this broken entity")},
                {"max", schema::integerRange("Entries per list (default 100)", 1, maxListed)},
                {"includePooled", schema::boolean("List Pooled pieces too (default true)")}
            });
            tool.readOnly = true;
            tool.handler = &getState;
            registry.add(std::move(tool));
        }
    }

    void registerDestructionTools(ToolRegistry& registry, const ToolContext& context)
    {
        registerFractureMeshTool(registry, context);
        registerDamage(registry);
        registerTrigger(registry);
        registerExplode(registry);
        registerGetState(registry);
    }
}
