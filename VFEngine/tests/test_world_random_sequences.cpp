#include <doctest.h>

#include "test_scene_ownership_fixture.hpp"

#include "world/SectorAssignment.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <sstream>

// VK-1950: random edits, saves, loads, unloads, undo, Play and restarts, compared with a small model of what has to exist. The
// light intensity of each entity is the number of its last edit, so an old copy that comes back is seen as well.
// The seeds are fixed, and the five without streaming notice it when one of the rules for a busy unload is taken out. But the
// files are read in the background, so the same seed can take another way in another run. A failed run prints all its steps.
// Left out, because they can bring an older value or a deleted entity back: a crash between the files of a save, and a save of
// the scene without the world.

using namespace world_test;
using world::SectorState;

namespace
{
    using Values = std::set<int>;

    struct Expected
    {
        bool must = false;
        bool may = false;
        Values values;
    };

    struct Tracked
    {
        int number = 0; // the uuids differ in each run, so a seed picks by this
        Expected now;    // alive or streamed out
        Expected onDisk; // in the next session
        // The files of these sectors still have it: an unload without a save gives the delete up.
        std::vector<world::SectorCoord> deletedIn;
    };

    // A tracked entity as an unload finds it.
    struct Leaving
    {
        entt::entity entity;
        bool inFile;
        bool lost; // saved, but not in this sector's file
    };

    struct Deleted
    {
        std::string text;
        uint64_t parent = 0; // none: the scene root
        std::vector<std::pair<uint64_t, Values>> entities;
    };

    struct RandomFixture : OwnershipFixture
    {
        std::mt19937 random;
        std::map<uint64_t, Tracked> model;
        std::vector<Deleted> deleted;
        std::ostringstream steps;
        int version = 1;
        bool streams = false;
        bool failed = false;
        const std::vector<glm::vec3> places{originPosition, homePosition, glm::vec3(450.0f, 0.0f, 450.0f),
                                            glm::vec3(650.0f, 0.0f, 50.0f)};

        // The ballast is not in the model. It makes one sector load and unload over several frames.
        RandomFixture(const char* directory, unsigned seed, int entities, int ballast, bool streamsInEdit)
            : OwnershipFixture(directory), random(seed), streams(streamsInEdit)
        {
            createWorld();
            for (int i = 0; i < entities; ++i)
                create();
            for (int i = 0; i < ballast; ++i)
                createEntity("Ballast", homePosition);
            REQUIRE(save());
            saved(true);
            setStreaming(streams);
        }

        int pick(std::size_t count) { return static_cast<int>(random() % static_cast<unsigned>(count)); }
        bool chance(int percent) { return pick(100) < percent; }
        glm::vec3 somewhere() { return places[pick(4)] + glm::vec3(pick(20) - 10.0f, 0.0f, pick(20) - 10.0f); }
        std::string nameOf(uint64_t uuid) const { return std::to_string(model.at(uuid).number); }
        void say(const std::string& text) { steps << text << "\n"; }

        void fail(const std::string& text)
        {
            say("FAILED: " + text);
            failed = true;
        }

        void setStreaming(bool on)
        {
            if (!on)
            {
                dispatcher().execute(we::ClearStreamingConfigOverrideCommand{});
                return;
            }
            we::SetStreamingConfigOverrideCommand command;
            command.config = dispatcher().query(we::GetPersistedStreamingConfigQuery{});
            command.config.editModeStreaming = true;
            command.config.loadRadius = 1.5f;
            command.config.unloadRadius = 2.5f;
            command.config.maxUnloadsPerFrame = 2;
            dispatcher().execute(command);
        }

        bool settle() { return updateUntil([] { return fileStatus().waitingEntities == 0 && !isLoading(); }); }

        static entt::entity find(uint64_t uuid) { return scene::EntityRegistry::findByUUID(uuid); }

        void stamp(uint64_t uuid)
        {
            registry().get<components::PointLightComponent>(find(uuid)).intensity = static_cast<float>(++version);
            model[uuid].now = {true, true, {version}};
        }

        uint64_t rootOf(uint64_t uuid)
        {
            scene::Entity entity(find(uuid));
            while (entity.getParent().getHandle() != sceneGraph->GetRoot().getHandle())
                entity = entity.getParent();
            return entity.getUUID().getValue();
        }

        static std::vector<uint64_t> treeOf(uint64_t uuid)
        {
            std::vector<uint64_t> result{uuid};
            for (auto& child : scene::Entity(find(uuid)).getChildren())
            {
                const auto below = treeOf(child.getUUID().getValue());
                result.insert(result.end(), below.begin(), below.end());
            }
            return result;
        }

        std::vector<uint64_t> living() const
        {
            std::vector<uint64_t> result;
            for (const auto& [uuid, tracked] : model)
                if (alive(uuid))
                    result.push_back(uuid);
            std::ranges::sort(result, {}, [&](uint64_t uuid) { return model.at(uuid).number; });
            return result;
        }

        world::SectorCoord placeOf(uint64_t uuid)
        {
            return worldService.getSectorManager().worldPositionToSectorCoord(
                registry().get<components::TransformComponent>(find(rootOf(uuid))).position);
        }

        // Without those whose sector unloads at this moment, or already loads again: what is edited there goes with it.
        std::vector<uint64_t> editable()
        {
            auto result = living();
            std::erase_if(result, [&](uint64_t uuid)
            {
                // None before its first entity joins.
                const auto* sector = worldService.getSectorManager().getSector(placeOf(uuid));
                return sector && sector->state != SectorState::Loaded && streaming().pendingEntityUnloads > 0;
            });
            return result;
        }

        static bool isIn(const nlohmann::json& entity, uint64_t uuid, Values* values)
        {
            bool found = entity.value("uuid", uint64_t{0}) == uuid;
            if (found && values && entity.contains("components") && entity.at("components").contains("pointLight"))
                values->insert(static_cast<int>(
                    entity.at("components").at("pointLight").at("intensity").get<float>()));
            if (const auto children = entity.find("children"); children != entity.end())
                for (const auto& child : *children)
                    found = isIn(child, uuid, values) || found;
            return found;
        }

        // The sector's file has a copy of it that is not marked as an old one.
        bool fileHas(const world::SectorCoord& coord, uint64_t uuid, Values* values = nullptr)
        {
            const auto* sector = worldService.getSectorManager().getSector(coord);
            if (!sector || sector->filePath.empty() || !fs::exists(sector->filePath))
                return false;
            const auto marks = worldFile().staleCopies;
            if (std::ranges::any_of(marks, [&](const auto& mark) { return mark.coord == coord && mark.entity == uuid; }))
                return false;
            std::vector<nlohmann::json> entities;
            REQUIRE(world::WorldSectorSerialization::loadSector(sector->filePath, entities));
            bool found = false;
            for (const auto& entity : entities)
                found = isIn(entity, uuid, values) || found;
            return found;
        }

        bool hasOtherCopy(const world::SectorCoord& coord, uint64_t uuid)
        {
            for (const auto& entity : savedRootEntities())
                if (isIn(entity, uuid, nullptr))
                    return true;
            for (const auto& other : worldService.getSectorManager().getAllSectorCoords())
                if (!(other == coord) && fileHas(other, uuid))
                    return true;
            return false;
        }

        void saved(bool complete)
        {
            for (auto& [uuid, tracked] : model)
            {
                if (complete)
                {
                    tracked.onDisk = tracked.now;
                    tracked.deletedIn.clear();
                    continue;
                }
                // Some of the files may be new.
                tracked.onDisk.must = tracked.onDisk.must && tracked.now.must;
                tracked.onDisk.may = tracked.onDisk.may || tracked.now.may;
                tracked.onDisk.values.insert(tracked.now.values.begin(), tracked.now.values.end());
            }
        }

        // Compares what is alive with the model.
        void look(const char* when)
        {
            std::map<uint64_t, int> copies;
            for (const auto entity : registry().view<components::UUIDComponent>())
                ++copies[registry().get<components::UUIDComponent>(entity).id.getValue()];
            const auto coords = worldService.getSectorManager().getAllSectorCoords();
            const bool allLoaded = !isLoading() && std::ranges::all_of(coords, [&](const auto& coord)
            {
                const auto* sector = worldService.getSectorManager().getSector(coord);
                return sector->filePath.empty() || sector->state == SectorState::Loaded;
            });
            for (auto& [uuid, tracked] : model)
            {
                const std::string name = std::string(when) + ": " + nameOf(uuid);
                const int count = copies.contains(uuid) ? copies[uuid] : 0;
                if (count > 1)
                    fail(name + " is there " + std::to_string(count) + " times");
                if (count > 0)
                {
                    const int value = static_cast<int>(
                        registry().get<components::PointLightComponent>(find(uuid)).intensity);
                    if (!tracked.now.may)
                        fail(name + " came back with the value " + std::to_string(value));
                    else if (!tracked.now.values.contains(value))
                        fail(name + " has the old value " + std::to_string(value));
                    tracked.now = {true, true, {value}};
                }
                else if (allLoaded)
                {
                    if (tracked.now.must)
                        fail(name + " is gone");
                    tracked.now = {};
                }
            }
        }

        // What is streamed out is in the file of a sector that is not loaded: the next save writes a loaded one without it.
        void checkStreamedOutIsInFiles()
        {
            if (isLoading())
                return;
            const auto& manager = worldService.getSectorManager();
            for (const auto& [uuid, tracked] : model)
            {
                if (!tracked.now.must || alive(uuid))
                    continue;
                const auto coords = manager.getAllSectorCoords();
                if (std::ranges::none_of(coords, [&](const auto& coord)
                                         { return stateOf(coord) != SectorState::Loaded && fileHas(coord, uuid); }))
                    fail(nameOf(uuid) + " is not in memory, and no sector that is not loaded has it");
            }
        }

        // Each living entity is as it is in the file of its sector, or that sector counts as edited. Otherwise the next unload
        // takes something that no file has. The scene file gets those that no loaded sector has.
        void checkNothingUnsavedIsHidden()
        {
            const auto& marks = worldService.getWorldDefinition().staleCopies;
            const auto& manager = worldService.getSectorManager();
            for (const auto& coord : manager.getAllSectorCoords())
            {
                const auto* sector = manager.getSector(coord);
                if (sector->state != SectorState::Loaded || unloadCheck(coord).unsavedEdits)
                    continue;
                std::vector<nlohmann::json> entities;
                if (!sector->filePath.empty() && fs::exists(sector->filePath))
                    REQUIRE(world::WorldSectorSerialization::loadSector(sector->filePath, entities));
                for (const uint64_t root : std::vector<uint64_t>(sector->entityUUIDs))
                {
                    if (!model.contains(root) || !alive(root) || !manager.hasEntitySector(root) ||
                        !(manager.getEntitySector(root) == coord))
                        continue;
                    for (const uint64_t uuid : treeOf(root))
                    {
                        Values values;
                        for (const auto& entity : entities)
                            isIn(entity, uuid, &values);
                        const int value = static_cast<int>(
                            registry().get<components::PointLightComponent>(find(uuid)).intensity);
                        if (!values.contains(value) ||
                            std::ranges::find(marks, world::StaleEntityCopy{0, coord, uuid}) != marks.end())
                            fail(nameOf(uuid) + " is not in the file of its sector, and the sector does not count as edited");
                    }
                }
            }
        }

        void restart(const char* when)
        {
            say(when);
            open(scenePath());
            setStreaming(streams);
            deleted.clear();
            for (auto& [uuid, tracked] : model)
            {
                tracked.now = tracked.onDisk;
                tracked.deletedIn.clear();
            }
            if (!settle())
                fail("the scene does not settle");
            look(when);
        }

        void create()
        {
            const auto parents = editable();
            const uint64_t parent = !parents.empty() && chance(40) ? parents[pick(parents.size())] : 0;
            const glm::vec3 position = somewhere();
            const auto entity = parent ? createEntity("E", glm::vec3(1.0f), live(parent)) : createEntity("E", position);
            registry().emplace<components::PointLightComponent>(raw(entity));
            if (chance(40))
                setDynamic(entity);
            model[uuidOf(entity)].number = static_cast<int>(model.size());
            stamp(uuidOf(entity));
            say("create " + nameOf(uuidOf(entity)) +
                (parent ? " under " + nameOf(parent) : " at " + std::to_string(static_cast<int>(position.x))));
        }

        void edit()
        {
            const auto entities = editable();
            if (entities.empty())
                return;
            const uint64_t uuid = entities[pick(entities.size())];
            const int kind = pick(100);
            if (kind < 45)
            {
                moveTo(live(uuid), somewhere());
                stamp(uuid);
                say("move " + nameOf(uuid));
            }
            else if (kind < 65)
            {
                if (rootOf(uuid) != uuid)
                    return;
                const bool spatial = chance(50);
                setSpatiallyLoaded(live(uuid), spatial);
                stamp(uuid);
                say((spatial ? "unpin " : "pin ") + nameOf(uuid));
            }
            else if (kind < 75)
            {
                if (rootOf(uuid) == uuid ||
                    !reparent(live(uuid), services::internal::toHandle(sceneGraph->GetRoot().getHandle())))
                    return;
                moveTo(live(uuid), somewhere());
                stamp(uuid);
                say("to the root " + nameOf(uuid));
            }
            else
            {
                // The new parent may be one whose sector unloads.
                const auto parents = living();
                const uint64_t parent = parents[pick(parents.size())];
                const auto tree = treeOf(uuid);
                if (std::ranges::find(tree, parent) != tree.end() || !reparent(live(uuid), live(parent)))
                    return;
                stamp(uuid);
                say("put " + nameOf(uuid) + " under " + nameOf(parent));
            }
        }

        void deleteOne(std::optional<world::SectorCoord> in = std::nullopt)
        {
            auto entities = living();
            std::erase_if(entities, [&](uint64_t uuid) { return in && !(placeOf(uuid) == *in); });
            if (entities.empty())
                return;
            const uint64_t uuid = entities[pick(entities.size())];
            events::scene::CopyEntityToJsonQuery copy;
            copy.entity = live(uuid);
            Deleted entry;
            entry.text = dispatcher().query(copy);
            if (rootOf(uuid) != uuid)
                entry.parent = scene::Entity(find(uuid)).getParent().getUUID().getValue();
            std::string names;
            for (const uint64_t id : treeOf(uuid))
            {
                entry.entities.emplace_back(id, model[id].now.values);
                names += " " + nameOf(id);
                model[id].now = {};
                model[id].deletedIn.clear();
                for (const auto& coord : worldService.getSectorManager().getAllSectorCoords())
                    if (stateOf(coord) == SectorState::Loaded && fileHas(coord, id))
                        model[id].deletedIn.push_back(coord);
            }
            REQUIRE(deleteEntity(live(uuid)));
            deleted.push_back(std::move(entry));
            say("delete" + names);
        }

        void undoDelete()
        {
            if (deleted.empty())
                return;
            const Deleted entry = deleted.back();
            deleted.pop_back();
            for (const auto& [uuid, values] : entry.entities)
                if (alive(uuid) || model[uuid].now.may)
                    return; // an unload gave the delete up
            events::scene::InstantiateEntityFromJsonCommand command;
            command.jsonText = entry.text;
            command.restoresDeleted = true;
            if (entry.parent && alive(entry.parent))
                command.parent = live(entry.parent);
            REQUIRE(dispatcher().execute(command).has_value());
            for (const auto& [uuid, values] : entry.entities)
            {
                model[uuid].now = {true, true, values};
                model[uuid].deletedIn.clear();
            }
            say("undo the delete of " + nameOf(entry.entities.front().first));
        }

        void saveAll(bool withLockedFile)
        {
            std::optional<LockedFile> locked;
            if (withLockedFile)
            {
                std::vector<fs::path> files;
                for (const auto& file : fs::recursive_directory_iterator(project))
                    if (file.is_regular_file())
                        files.push_back(file.path());
                std::ranges::sort(files);
                const fs::path file = files[pick(files.size())];
                locked.emplace(file.string());
                say("locked: " + file.filename().string());
            }
            const bool complete = save();
            say(complete ? "save" : "save failed");
            if (!complete && !withLockedFile)
                fail("nothing stands in the way of this save");
            saved(complete);
        }

        void loadOne()
        {
            const auto coords = worldService.getSectorManager().getAllSectorCoords();
            const auto coord = coords[pick(coords.size())];
            if (worldService.getSectorManager().getSector(coord)->filePath.empty())
                return;
            worldService.loadSector(0, coord);
            say("load " + std::to_string(coord.x) + "," + std::to_string(coord.z));
            if (stateOf(coord) != SectorState::Loading || chance(30))
                return;
            REQUIRE(updateUntil([] { return streaming().pendingFileLoads == 0; }));
            look("it fills");
            deleteOne(coord);
            if (chance(70))
                undoDelete();
        }

        void unloadOne()
        {
            const auto coords = worldService.getSectorManager().getAllSectorCoords();
            const auto coord = coords[pick(coords.size())];
            const auto* sector = worldService.getSectorManager().getSector(coord);
            if (sector->state != SectorState::Loaded || sector->filePath.empty())
                return;

            std::map<uint64_t, Leaving> before;
            std::set<uint64_t> hasToGo;
            std::set<uint64_t> waits;
            for (const uint64_t root : sector->entityUUIDs)
            {
                if (!model.contains(root) || !alive(root) || rootOf(root) != root)
                    continue;
                bool allInFile = true;
                for (const uint64_t uuid : treeOf(root))
                {
                    const bool inFile = fileHas(coord, uuid);
                    before[uuid] = {find(uuid), inFile, !inFile && hasOtherCopy(coord, uuid)};
                    allInFile = allInFile && inFile;
                }
                if (allInFile && !world::neverStreams(world::readEntityStreamingTraits(scene::Entity(find(root)))))
                    hasToGo.insert(root);
                waits.insert(root);
            }

            const std::string name = std::to_string(coord.x) + "," + std::to_string(coord.z);
            if (!worldService.unloadSector(0, coord))
            {
                say("unload " + name + " refused");
                if (chance(50))
                    return;
                // A save removes every reason.
                // Not until none waits: one that an unload left behind may wait for a sector that stays unloaded.
                updateFrames(3);
                REQUIRE(updateUntil([] { return !isLoading(); }));
                look("before the save");
                saveAll(false);
                if (stateOf(coord) == SectorState::Loaded && !worldService.unloadSector(0, coord))
                    fail("the sector does not unload after a save: " + unloadCheck(coord).refusal);
                REQUIRE(updateUntil([] { return streaming().pendingEntityUnloads == 0; }));
                return;
            }
            say("unload " + name);
            if (chance(70))
                editWhileItUnloads(before, waits);
            if (chance(20))
            {
                worldService.loadSector(0, coord);
                say("load it again at once");
            }
            REQUIRE(updateUntil([] { return streaming().pendingEntityUnloads == 0; }));
            for (const auto& [uuid, was] : before)
            {
                if (find(uuid) == was.entity) // otherwise it has gone, and may be back from the file by now
                    continue;
                if (was.lost)
                    fail("the unload took " + nameOf(uuid) + ", and the sector's file does not have it");
                // Edits that were not saved are given up.
                Values values = model[uuid].onDisk.values;
                fileHas(coord, uuid, &values);
                model[uuid].now = {model[uuid].onDisk.must, true, values};
            }
            for (const uint64_t root : hasToGo)
                if (before.contains(root) && find(root) == before[root].entity)
                    fail("the unload kept " + nameOf(root) + ", which the file has");
            for (auto& [uuid, tracked] : model)
            {
                if (tracked.now.may || std::ranges::find(tracked.deletedIn, coord) == tracked.deletedIn.end())
                    continue;
                tracked.now = {false, true, tracked.onDisk.values};
                fileHas(coord, uuid, &tracked.now.values);
                tracked.onDisk.must = false;
                tracked.deletedIn.clear();
            }
        }

        // `before` loses what stays alive now, and `waits` the roots that do not unload any more.
        void editWhileItUnloads(std::map<uint64_t, Leaving>& before, std::set<uint64_t>& waits)
        {
            const auto aFrame = [&]
            {
                if (streaming().pendingEntityUnloads > 8 || chance(20)) // it takes 8 of them
                    updateFrames(1);
            };
            aFrame();
            const auto sortedByNumber = [&](std::vector<uint64_t> uuids)
            {
                std::ranges::sort(uuids, {}, [&](uint64_t uuid) { return model.at(uuid).number; });
                return uuids;
            };
            for (int count = 1 + pick(4); count > 0; --count)
            {
                std::vector<uint64_t> leaving;
                for (const auto& [uuid, was] : before)
                    if (find(uuid) == was.entity)
                        leaving.push_back(uuid);
                leaving = sortedByNumber(leaving);
                if (leaving.empty())
                    return;
                auto staying = streams ? editable() : living();
                std::erase_if(staying, [&](uint64_t uuid) { return before.contains(uuid); });
                uint64_t uuid = leaving[pick(leaving.size())];
                const int kind = pick(100);
                if (kind < 50)
                {
                    std::erase_if(leaving, [&](uint64_t id) { return waits.contains(id) || rootOf(id) == id; });
                    if (leaving.empty())
                        continue;
                    uuid = leaving[pick(leaving.size())];
                    const auto tree = treeOf(uuid);
                    std::erase_if(staying, [&](uint64_t id) { return std::ranges::find(tree, id) != tree.end(); });
                    const bool toRoot = staying.empty() || chance(40);
                    const uint64_t parent = toRoot ? 0 : staying[pick(staying.size())];
                    REQUIRE(reparent(live(uuid), toRoot ? services::internal::toHandle(sceneGraph->GetRoot().getHandle())
                                                        : live(parent)));
                    if (toRoot)
                        moveTo(live(uuid), somewhere());
                    say("take " + nameOf(uuid) + " out, " + (toRoot ? "to the root" : "under " + nameOf(parent)));
                    const auto keep = [&](const auto& self, uint64_t id) -> void
                    {
                        if (waits.contains(id))
                            return;
                        before.erase(id);
                        stamp(id);
                        for (auto& child : scene::Entity(find(id)).getChildren())
                            self(self, child.getUUID().getValue());
                    };
                    keep(keep, uuid);
                }
                else if (kind < 70)
                {
                    const entt::entity parent = scene::Entity(find(uuid)).getParent().getHandle();
                    events::scene::CopyEntityToJsonQuery copy;
                    copy.entity = live(uuid);
                    events::scene::InstantiateEntityFromJsonCommand undo;
                    undo.jsonText = dispatcher().query(copy);
                    undo.parent = services::internal::toHandle(parent);
                    undo.restoresDeleted = true;
                    const auto tree = treeOf(uuid);
                    REQUIRE(deleteEntity(live(uuid)));
                    REQUIRE(dispatcher().execute(undo).has_value());
                    say("delete " + nameOf(uuid) + " and undo it");
                    for (const uint64_t id : tree)
                    {
                        before.erase(id);
                        waits.erase(id);
                        stamp(id);
                    }
                }
                else if (kind < 85 && !staying.empty())
                {
                    const uint64_t arrival = staying[pick(staying.size())];
                    const auto tree = treeOf(arrival);
                    if (std::ranges::find(tree, uuid) != tree.end() || !reparent(live(arrival), live(uuid)))
                        continue;
                    stamp(arrival);
                    say("put " + nameOf(arrival) + " under " + nameOf(uuid) + ", which goes");
                }
                else
                {
                    const uint64_t parent = leaving[pick(leaving.size())];
                    const auto tree = treeOf(uuid);
                    if (std::ranges::find(tree, parent) == tree.end() && reparent(live(uuid), live(parent)))
                        say("put " + nameOf(uuid) + " under " + nameOf(parent) + ", both go");
                }
                aFrame();
            }
        }

        void playAndStop()
        {
            lookFrom(places[pick(4)]);
            play();
            say("play");
            for (int frame = pick(6); frame > 0; --frame)
            {
                updateFrames(1);
                if (chance(30))
                    lookFrom(places[pick(4)]);
                const auto there = living();
                if (there.empty())
                    continue;
                const uint64_t uuid = there[pick(there.size())];
                if (chance(40))
                    moveTo(live(uuid), places[pick(4)]);
                else if (chance(15))
                    deleteEntity(live(uuid));
            }
            stop();
            persistence.update();
            setStreaming(streams);
        }

        void step()
        {
            const int kind = pick(100);
            if (kind < 8)
                create();
            else if (kind < 40)
                edit();
            else if (kind < 47)
                deleteOne();
            else if (kind < 53)
                undoDelete();
            else if (kind < 62)
                saveAll(false);
            else if (kind < 66)
                saveAll(true);
            else if (kind < 75)
                loadOne();
            else if (kind < 88)
                unloadOne();
            else if (kind < 92)
                playAndStop();
            else if (kind < 94)
                restart("next session");
            else
                updateFrames(1 + pick(5));

            if (streams && chance(40))
            {
                const int place = pick(4);
                lookFrom(places[place]);
                updateFrames(pick(8));
                say("camera to place " + std::to_string(place));
            }
            look("now");
            checkNothingUnsavedIsHidden();
            checkStreamedOutIsInFiles();
        }

        // What the files have in the end, with every sector loaded, in two sessions.
        void finish()
        {
            saveAll(false);
            streams = false;
            for (int session = 0; session < 2 && !failed; ++session)
            {
                restart("a session in the end");
                for (const auto& coord : worldService.getSectorManager().getAllSectorCoords())
                    worldService.loadSector(0, coord);
                if (!settle())
                    fail("the sectors do not settle");
                look("everything loaded");
                saveAll(false);
            }
        }

        void run(int count)
        {
            for (int i = 0; i < count && !failed; ++i)
                step();
            if (!failed)
                finish();
            INFO(steps.str());
            CHECK_FALSE(failed);
        }
    };
}

TEST_SUITE("WorldRandomSequences")
{
    TEST_CASE("VK-1950: no edit, save, load, unload or undo loses or doubles an entity")
    {
        for (const unsigned seed : {9u, 11u, 19u, 27u, 37u})
        {
            CAPTURE(seed);
            RandomFixture f("VertexForge_VK1950_Random", seed, 8, 16, false);
            f.run(60);
        }
    }

    TEST_CASE("VK-1950: nor while the camera streams sectors in and out")
    {
        for (const unsigned seed : {18u, 19u, 20u, 30u})
        {
            CAPTURE(seed);
            RandomFixture f("VertexForge_VK1950_RandomStreaming", seed, 50, 0, true);
            f.run(30);
        }
    }
}
