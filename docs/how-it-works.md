# How a move works

## Why not the Content Browser?

Fab and the Epic launcher always install an asset pack at the folder it was built in, for example `/Game/Castle`. There is no setting to choose another destination, because every package stores the full paths of what it references. Projects that keep vendor content under a folder such as `/Game/ThirdParty` have to move each pack afterwards.

The Content Browser's move is fragile on packs:

- It loads every asset in the folder, including the demo maps and their World Partition actor files. Loading a World Partition map can set it up as a background world, and on UE 5.8 a bulk move can set the same map up twice and hit `!WorldPartition->IsInitialized()` in `Level.cpp`.
- Moving and deleting maps can leave actor files (`__ExternalActors__`, `__ExternalObjects__`) behind with no map that owns them.
- A resave that runs while a referenced struct or class cannot be found saves the damage into the file.

Moving the files on disk instead has its own trap. Every World Partition actor file records the path of its map, and the asset registry silently ignores an actor file whose folder does not match that path (`FAssetRegistryImpl::ShouldSkipGatheredAsset`). World Partition finds actors only through the registry, so a map moved on disk opens empty, and a resave of it finds no actors to fix. The package redirect does not help here. Asset Mover rewrites those actor files before it resaves the map.

## The steps

Asset Mover runs package loads and saves in isolated Unreal processes and checkpoints progress in the project's Saved directory.

| Stage | What happens |
|---|---|
| WaitForEditor | Waits for the editor that started the job to close. |
| Preflight | Refuses to start if an editor is running, either path is outside this project's content, a source or destination tree (including external actors and objects) contains a symbolic link or junction, the destination exists (unless replacing), a map named like the folder shares its actor folder, a redirect conflicts or would chain, `Package.Relocation` is on, or the backup will not fit. Records an inventory: packages, classes, maps, VFX, actor and object files. |
| Backup | Copies the pack and its actor/object folders (and anything being replaced) to `Saved/AssetMover/Backups/<job>`, then compares file counts and sizes. |
| ClearDestination | For a replace (a pack update), removes the previous copy after the backup. |
| Move | Renames the content, external actor, and external object folders. When a rename crosses volumes, it compares file hashes before publishing the copy and retiring the original. |
| Redirect | Adds three permanent wildcard redirects to `Config/DefaultEngine.ini`: `+PackageRedirects=(OldName="/Game/Pack/...",NewName="/Game/ThirdParty/Pack/",MatchWildcard=true)`, and the same for `/Game/__ExternalActors__/Pack` and `/Game/__ExternalObjects__/Pack`, because a package that imports from an actor or object file names that file's package directly. The original file is copied to the job folder first, and the new one is written to a temporary file and read back before it replaces the original. |
| ResaveAssets | Loads non-map packages in dependency-sensitive order, with separate Niagara and Cascade workers. Checks serialized hard dependencies before saving. A per-package snapshot protects the original bytes. Load and save diagnostics and the serialized import, top-level asset, level actor, and soft-package identities determine whether to keep the save. |
| RehomeActors | For each map with actor files, a worker process loads the map, then loads each actor file into it through the redirect and saves it at once, so the file records the map's new path and the registry sees it again. One process per map. An actor file that loads with problems, or that has nothing in it the engine can create (for example an actor whose Blueprint the vendor did not ship), is not saved; the report names what it is missing, because that actor will not appear in its map. |
| ResaveMaps | Checks serialized imports in the map and its external packages before starting a dedicated ResavePackages process. Snapshots the map and its companion files. Keeps the resave when the commandlet completes, the log is clean, and the package tables retain their serialized identities. Otherwise it keeps or restores the original bytes and reports the reason. |
| Verify | Fresh processes load the assets, each map, and its World Partition actors. Map verification uses up to two processes by default. The old-path scan streams package files and reports matches and unreadable files. |

The job writes checkpoints to `Saved/AssetMover/Jobs/<job>/report.json`. A map snapshot stays available until its result has been committed. Package snapshots also protect an interrupted save when the full-pack backup is off. Restoring an individual asset restores its Unreal package files and leaves other files such as a matching `.fbx` or `.txt` untouched. The project lock serializes commandlet jobs and batch runs.

## Limitations

- The package-table guard uses UE 5.8's package reader. It checks serialized identities and load diagnostics. Project-specific behavior still needs an editor check.
- Nothing has been built or run on macOS. There the run uses the editor executable itself, since there is no `UnrealEditor-Cmd`.
- Only folders under one content root are supported, and the orphan scan covers `/Game` only.
- Paths stored as plain text are not rewritten; the redirect covers them.
- World Partition content in external data layers, content bundles or other containers is not handled specially.
- Actors that were already broken in the vendor's pack (a missing Blueprint class, a foliage mesh at a path the vendor changed) cannot be rewritten, so after the move they no longer appear in their map. They did not work before the move either; the report lists each one and what it needs.
