#pragma once
#include <asset/AssetDatabase.hpp>
#include <asset/PathMove.hpp>
#include <cstddef>
#include <cstdint>
#include <string>
#include <memory>
#include <map>
#include <vector>

namespace services
{
    class IUndoableCommand
    {
    public:
        virtual ~IUndoableCommand() = default;
        virtual void execute() = 0;
        virtual void undo() = 0;
        virtual std::string getDescription() const = 0;

        // Approximate heap bytes this command holds, for the undo service's byte budget.
        // Default 0 = negligible; only snapshot-shaped commands (terrain strokes, cave
        // strokes) override it. A depth-only cap cannot bound RAM when one entry ranges
        // from a few bytes (a file rename) to megabytes (a terrain paint stroke).
        virtual size_t getMemoryFootprint() const { return 0; }
    };

    // Snapshot of the undo service's history state, for the preferences UI and for
    // testing the trim behaviour end to end.
    struct UndoHistoryStats
    {
        size_t undoCount = 0;
        size_t redoCount = 0;
        size_t totalBytes = 0;  // across BOTH stacks
        size_t maxDepth = 0;    // 0 = unlimited
        size_t maxBytes = 0;    // 0 = unlimited
    };

    // VK-1970: all the files and folders that one operation moved, with one pass over the references to them. An item
    // that cannot move stops the undo or the redo there, and the next one goes on from there.
    class MoveFilesUndoCommand : public IUndoableCommand
    {
    public:
        MoveFilesUndoCommand(std::vector<asset::PathMove> moves, std::string projectRoot)
            : moves(std::move(moves))
              , applied(this->moves.size())
              , projectRoot(std::move(projectRoot))
        {
        }

        void execute() override;
        void undo() override;
        std::string getDescription() const override
        {
            return moves.size() == 1 ? "Move " + moves.front().from
                                     : "Move " + std::to_string(moves.size()) + " items";
        }

        std::vector<asset::PathMove> moves; // in the order they were made
        size_t applied; // moves[0, applied) are done, the others undone
        std::string projectRoot;
    };


    class CopyFileUndoCommand : public IUndoableCommand
    {
    public:
        CopyFileUndoCommand(std::string source, std::string dest)
            : sourcePath(std::move(source))
              , destPath(std::move(dest))
        {
        }

        void execute() override;
        void undo() override;
        std::string getDescription() const override { return "Copy " + sourcePath; }

        std::string sourcePath;
        std::string destPath;
        uint64_t copyGuid = 0; // the copy's AssetGUID, which a redo gives it again; 0 = none
        std::vector<std::string> createdSidecars; // written by the copy; undo also removes a .vfmeta it got later
        // A copied folder: the GUID of each asset in it, for a redo. By resource::foldedPathKey of the path of its
        // .vfmeta in the folder.
        std::map<std::string, uint64_t> folderGuids;
    };


    class DeleteFileUndoCommand : public IUndoableCommand
    {
    public:
        DeleteFileUndoCommand(std::string path, std::string backup)
            : originalPath(std::move(path))
              , backupPath(std::move(backup))
        {
        }

        void execute() override;
        void undo() override;
        std::string getDescription() const override { return "Delete " + originalPath; }

        std::string originalPath;
        std::string backupPath;

        // .vfmeta sidecar backup so undo restores the asset's GUID. Also set when the .vfmeta could not go to the
        // trash and is still beside the place of the asset.
        std::string metaOriginalPath;
        std::string metaBackupPath;

        // VK-1646: a terrain's .vfterrainlayers sidecar, trashed and restored with it. Without
        // this, undoing a terrain delete would bring back a file whose flag bit 6 promises a
        // sidecar that no longer exists — the terrain would open flattened with layer editing
        // disabled, and the artist's stack would be gone for good.
        std::string layersOriginalPath;
        std::string layersBackupPath;

        // A mesh's .vfCollider sidecar (its generated convex hulls), trashed and restored with it
        std::string colliderOriginalPath;
        std::string colliderBackupPath;

        // Assets that referenced this one at delete time; re-scanned on undo
        // to restore their dependency-graph edges
        std::vector<std::string> dependentPaths;
        // The deleted assets as the database knew them; undo takes their GUIDs back from a copy that got one since
        std::vector<asset::AssetDatabaseEntry> ownedAssets;
        std::string projectRoot;
    };


    // Adapts a shared_ptr<IUndoableCommand> so it can be stored in the
    // unique_ptr-based undo stacks (used by the PushUndoableCommand event,
    // which lets services that don't hold the undo service push commands).
    class SharedUndoCommand : public IUndoableCommand
    {
    private:
        std::shared_ptr<IUndoableCommand> inner;

    public:
        explicit SharedUndoCommand(std::shared_ptr<IUndoableCommand> c)
            : inner(std::move(c))
        {
        }

        void execute() override { if (inner) inner->execute(); }
        void undo() override { if (inner) inner->undo(); }
        std::string getDescription() const override
        {
            return inner ? inner->getDescription() : std::string();
        }

        // Must forward: PushUndoableCommand wraps EVERY event-pushed command in this
        // adapter, so without the forward the byte budget silently reads zero for all
        // of them.
        size_t getMemoryFootprint() const override
        {
            return inner ? inner->getMemoryFootprint() : 0;
        }
    };


    class BatchUndoCommand : public IUndoableCommand
    {
    private:
        std::string description;
        std::vector<std::unique_ptr<IUndoableCommand>> commands;
        // VK-1930: commands[0, applied) are done, the others undone. A command that throws stops the batch there, and
        // the next undo or redo goes on from there instead of repeating the ones before it.
        size_t applied = 0;

    public:
        explicit BatchUndoCommand(std::string desc)
            : description(std::move(desc))
        {
        }

        // The command has been carried out already.
        void addCommand(std::unique_ptr<IUndoableCommand> cmd)
        {
            commands.push_back(std::move(cmd));
            applied = commands.size();
        }

        bool hasCommands() const
        {
            return !commands.empty();
        }

        size_t getCommandCount() const
        {
            return commands.size();
        }

        void execute() override
        {
            for (; applied < commands.size(); ++applied)
            {
                commands[applied]->execute();
            }
        }

        void undo() override
        {
            for (; applied > 0; --applied)
            {
                commands[applied - 1]->undo();
            }
        }

        std::string getDescription() const override { return description; }

        size_t getMemoryFootprint() const override
        {
            size_t total = 0;
            for (const auto& cmd : commands)
            {
                if (cmd)
                    total += cmd->getMemoryFootprint();
            }
            return total;
        }
    };
}
