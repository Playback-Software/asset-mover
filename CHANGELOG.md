# Changelog

## Unreleased

### Pack updates, previews and planning

- **Local modification protection.** A successful move records the destination's files (size and MD5) as a baseline tied to the job and the canonical folder. A Replace compares the destination with it in the preview and again right before the old copy is deleted, and reports locally modified, added and deleted files. `-LocalChanges=Warn|Block|Allow` and a setting choose what happens (default Warn); a missing or stale baseline is unknown and never blocks. A rollback puts the previous baseline back. Packages are never merged and the backup is still mandatory.
- **Deep replacement compatibility preview.** `-Preview -DeepCompare` and the Move page's **Review update** compare the exported objects of the packages a replacement keeps: removed and renamed objects, changed top-level classes, the project packages that import them, and packages that could not be read. Read only; nothing is redirected.
- **Rollback impact preview.** `-PreviewRollback=<JobId>` and History's **Preview restore** report backup integrity and ownership, newer overlapping jobs, the files that would be set aside and restored, redirects removed or kept, and project assets that reference packages that would disappear. The rollback's checks moved into one read-only function the real rollback also uses. The preview is stored apart from the job.
- **Batch planning.** `-PlanBatch=<manifest.json>` simulates a batch in order against a virtual layout and reports duplicate or nested destinations, sources an earlier job moved away, redirect chains, references to packages a Replace removes, and the disk space the whole batch needs. It writes `plan.json` and `plan.md` under `Saved/AssetMover/Plans`.

### Preflight checks

- **Path portability.** `-Portability=Native|Win64|Linux|Both` (and a setting) checks the projected destination, backup, snapshot, staging and rollback names, using the strings the file system reported, before Unreal folds their case: Windows reserved names, invalid characters, trailing spaces and periods, files and folders that differ only in case, over-long names, and a configurable path length budget. Definite collisions block; paths over the budget warn unless strict. Nothing is renamed.
- **Write access and source control.** `-CheckWriteAccess` and `-SourceControl=Off|Check|Require` build the set of files a move changes and report which are read-only, checked out by someone else, or unknown to the provider. Read only: nothing is checked out, locked, reverted or submitted, and a dry run makes no write probes.
- **Peak disk space forecast.** Preflight computes the most space each volume needs at one moment (backup, cross-volume staging, one package or map snapshot) plus **Minimum Free Space GB** (default 10), subtracting space a step frees or reuses. It appears in `report.json`, `report.md` and batch plans. Rollback has its own forecast in the preview. Nothing is deleted to make room.

### Recovery

- **World Partition actor identity.** `-VerifyActorIdentity` takes a read-only actor inventory of each map before the move and compares it by GUID with the destination afterwards: missing, unexpected and duplicate GUIDs, actors that became invisible or no longer load, and incomplete baselines. Map snapshots are kept until the map's check passes.
- **Selective actor recovery.** The report records each actor failure (owning map, actor package, category, missing dependency). `-Resume=<JobId> -RetryActorsFor=<Map>` (with `-RetryActorsFile=` or `-RetryActors=`) redoes just those actor files after checking they belong to the job and the map, saving the selection first and keeping unselected findings. History has **Retry failed assets**, **Retry actors in this map** and **Retry selected findings**.

### Visibility

- **Live worker diagnostics.** `progress.json` has a `workers` array (worker, process id, elapsed time, time since package progress and log growth, activity, the idle and log-only limits, log path) and the progress window shows each worker's activity with **Open worker log**. Observation only: timeouts, termination and relaunch are unchanged.

All new report and manifest fields are optional, so 0.1.0 and 0.2.0 jobs, reports and backups still load and roll back.

- Preflight names and refuses symbolic links and junctions anywhere inside a pack, its replacement or their external actor and object folders. Backup also checks the tree before copying.
- Workers stop after 30 minutes without package progress or log growth. Log output alone can extend a slow step to two hours. Adjust both limits with **Worker Stall Minutes** or `-WorkerStallMinutes=N`. The report explains which limit was reached and names the worker log. Recovery snapshots are kept.
- The source builds on Unreal Engine 5.8 and 5.9. The plugin file no longer names one engine version, because a 5.9 editor refused to load it. Release zips are still built for one version and say which.
- Resume stops if a job has already run and its report is missing. This protects the backup of a replaced pack. A missing report also blocks automatic editor relaunch if the move started.
- Cross-volume moves check file contents before publishing a copy. If cleanup was interrupted, Resume checks that every remaining original still matches its destination before removing it.
- Restoring an interrupted asset save preserves unrelated files that share its name, such as source art and notes.
- Redirect checks now distinguish config values that differ only in case, as Unreal does. Rollback detects case-only edits to a redirect.
- Preview and dry runs reject quarantine and worker operations. The command line checks saved job IDs before writing launch files and refuses to resume a different job.
- The rollback and backup tests clean up their restored actor files and directory links so they can run again in the same project.

## 0.2.0 (2026-12-09)

First public release, on GitHub, with prebuilt binaries for Win64 and Linux. Still an alpha for Unreal Engine 5.8. See [Validation](docs/validation.md) for what has been tested.

### Safety

Many fixes to recovery, backups and redirects, found in repeated reviews of the 0.1.0 code. Jobs, reports and backups from 0.1.0 are still read, and their rollbacks still work.

- **Map snapshots and restores survive a crash at any point.** Live map files are parked outside the snapshot, cross-volume copies are checked by size and MD5, and each snapshot records what it holds. A damaged snapshot, or one with folders that are links, is refused before any live file changes. The editor is not reopened while any job still has an unrestored snapshot, an unfinished restore or rollback, or a move whose redirects were never installed; the warning names the job.
- **Backups belong to one job.** A backup folder is claimed with a marker naming its job and project, and nothing writes into, restores from or deletes a folder that names another, or a folder that is or became a link into content. Each backup has a per-file MD5 manifest that rollback checks.
- **Rollback order and overlaps.** Rollbacks are ordered by when a job last changed content, not when it started. Overlaps are found through folder names and through the folders on disk the job recorded, including plugin mounts that are no longer loaded. A new move is refused while an overlapping rollback is unfinished, and a refused or stopped rollback puts the move's report back as it was.
- **Stop after this step** can no longer stop a move between clearing the destination and moving the pack, or before its redirects are written.
- **Redirects** are read the way the engine reads them (quoting, `MatchWildcard`, `-PackageRedirects`, multi-line values, `~` commands). A move is refused when a later config layer, `-DefEngineIni=`, `-ini:Engine:[CoreRedirects]` or `UE-CmdLineArgs` would erase or override its redirects. Rollback keeps redirects that were there before the job and refuses ones that were edited since. A `[CoreRedirects]` section the move created is removed again with its last redirect.
- **Running-editor checks** read each editor's command line and `UE-CmdLineArgs` and pick its project the way the engine does, on Windows, Linux and macOS. On Windows, an `UnrealEditor-Cmd.exe` running another project no longer blocks a move.

### Repository

- Moved to GitHub. Added installation, contributing and security docs, a code of conduct, issue templates, and release zips with the docs and license inside.
- Tests named after review rounds have descriptive names. Tests that run the Redirect stage put the project's `DefaultEngine.ini` back afterwards.

## 0.1.0 (2026-12-06)

First release, an alpha for Unreal Engine 5.8 on Win64 and Linux. See [Validation](docs/validation.md) for what has been tested.

### Editor GUI

A GUI, so people other than scripts and agents can use Asset Mover without reading the README first.

- **Asset Mover tab** (Tools > Asset Mover, or right-click a folder > Move Safely). Replaces the old move dialog.
  - **Move**: pick the folder (new packs are suggested), see what's in it, choose where it goes and the options, and read plain-language checks before anything happens, each with a fix where there is one.
  - **History**: every move with what happened, what state the project is in, what to look at, and each step. Resume or restore from here.
  - **Cleanup**: orphaned actor files, the quarantine (put back or delete) and backups.
- **Progress window** while the editor is closed. It is drawn in the `-run=AssetMover` process by Slate's standalone renderer and shows each step, the current file, overall progress, the log, and the result. **Stop after this step** finishes the current step and then stops. Closing the window asks first; hiding it never stops the work. The editor waits until the window is up before it closes, and falls back to a console run if no window can open.
- The window is optional. **Editor Preferences > Plugins > Asset Mover > Show Progress Window** (per user, default on) sets it, and the Move page can switch it per move. Command-line runs show it only with `-Gui`, so scripts and agents never get one.
- **Restore from backup** in History and in the window runs the resumable rollback (`-Resume=<JobId> -Rollback`), in a window of its own. A finished rollback also removes the folders the move created that are now empty.
- Resume and restore started from the window run as a new process that waits for the old one to release the project lock (`-AfterPid=<pid>`).
- Plain-language results shared by the window, History and `report.md`. For example, actor files that couldn't be updated are grouped by map ("16 actors won't appear in Castle_Demo") with what they need and whether they were already broken. `report.md` now opens with that summary.
- `progress.json` in each job folder: the current step and how far it has got, rewritten twice a second.
- The running-editor check ignores the editor that asks, so the Move page can use it; on macOS it counts interactive editors and ignores commandlets.
- Console command `AssetMover.Open [Move|History|Cleanup] [folder or job id]`.
- A test for the plain-language findings.
- Fixed: a run's log path variable shadowed the engine's `LogPath` category, which MSVC rejects (C4459).
- `report.md` after a rollback says the redirects were removed, and counts of one read "1 map".

### Fixes (2026-12-04)

- Fix a hang when move resume or rollback compares non-empty package files.
- Read the full comma-separated `-RetryPackages` list without requiring quotes.

### Package checks, preview, rollback and batches (2026-12-03)

- Accept UE 5.8 saves that migrate the legacy package metadata export into the package header. This fixes unnecessary restores of assets and maps in older packs such as Pure Nature Islands.
- Check serialized package imports before resaving and retain package snapshots until the saves pass validation. Map resaves also compare import, top-level asset, level actor, and soft-package identities before accepting the new files.
- Fix the Linux editor launch deadlock and add same-project process detection, project-wide commandlet locking, and full GUIDs for jobs.
- Commit job checkpoints atomically. Stage cross-volume copies before publishing them and preserve the commandlet’s completion status as the process exit code.
- Add `-Preview`, selected package and map retries, and resumable rollback with backups and job-owned redirect cleanup.
- Add serial batch manifests with warning policies, resume, and JSON progress.
- Verify independent maps with bounded parallelism, avoid repeated destination scans in workers, and stream old-path checks.

### Processes that finish but never end (2026-12-02)

Fixes from moving four Fab packs (755 to 1,842 packages each) on a machine where Unreal processes finish but do not end.

- A child process that has set its exit code, or written the last line of its log, and has not ended 20 seconds later is ended, and the job moves on with the exit code it set (or the result its log reports). Before, the job waited forever.
- A map resave is judged by its log (ResavePackages returned 0 and the engine shut down normally), not by the process exit code alone, so a finished resave that was ended from outside with code 1 is no longer put back.
- Fixed: a map resave could drop objects the loader could not create (for example an actor whose class is in a disabled plugin) and still be kept, because ResavePackages never prints the loader's deferred messages, so its log looked clean. Every child process now prints them before it ends.
- A log that cannot be read counts as a problem instead of as a clean log.
- WaitForEditor treats the editor as closed once it has set its exit code and ends it after 20 seconds; Preflight no longer counts editors stuck like this as running.
- `-Retry` (with `-Resume=<JobId>`) redoes RehomeActors when actor files were not rewritten and ResaveMaps for maps that were put back, then Verify, even for a finished job.
- A worker's stale `.tmp` report from an earlier run is deleted before the worker starts, so it can never be read as the new report.

### First pipeline (2026-10-28)

Status: builds on UE 5.8 Win64 (unity and non-unity) and the automation tests pass. Tested end to end on the Island Castle pack (444 packages, two World Partition demo maps, 2,195 actor files) in a throwaway project. During bring-up a launcher update to the engine's Fab plugin added a `FabToolset` module that the installed engine's precompiled build rules did not know, so builds needed `-DisablePlugin=Fab`; Fab 0.0.21 (2026-10-28) removed that module and normal builds work again.

- Headless move pipeline (`-run=AssetMover`): wait for the editor, preflight, backup, optional replace, disk move with actor and object folders, permanent wildcard package redirects, guarded resave, actor rehoming, per-map resave, verification, resumable state and a Markdown report.
- Actor rehoming. The asset registry ignores an actor file whose folder does not match the map path recorded in it, so after a disk move World Partition maps opened empty and their resave fixed no actors. Each actor file is now loaded into its map through the redirect and saved, then the map is resaved.
- Resave worker that refuses to save a package whose load logged an error or a lost-data warning (linker, class, property, serialization, load errors for objects the loader could not create, and map check, which reports data such as foliage instances dropped on load; the loader's deferred messages are flushed after each load so they count against the right package), and retries in a fresh process any package that first loaded as a dependency of such a load.
- Each map is resaved and verified in its own process. A map whose resave fails, or logs lost-data warnings, is put back from a snapshot taken just before the resave; if that fails the job stops and the next run retries.
- Verification loads every World Partition actor of each map, even when some of its actor files are hidden, and reports any map whose actor files the registry cannot see.
- Redirects also cover the moved actor and object package names; the ini edit backs up the original, writes through a checked temporary file, and refuses to chain redirects.
- Engine and other non-project content cannot be moved, and a map named like the moved folder blocks the move.
- A package that crashes a saving worker is put back from the backup; a Move that stopped part way resumes; job state files fall back to their temporary copy and a stage does not start if its state cannot be written.
- Editor: Content Browser folder action and move dialog, notice for new top-level folders, quarantine of actor files left behind by a deleted or moved map (never the folders of another live map), orphan scan, and a notice with the report after each job.
- Automation tests for path validation, path mapping, redirect editing, text scanning, resave ordering and lost-data log detection.
- Fixed during bring-up: a local variable named `LogPath` shadowed the engine's `LogPath` log category (C4459, an error in Unreal builds).
