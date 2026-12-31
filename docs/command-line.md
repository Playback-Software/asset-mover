# Command line

For scripts, CI and agents. Use `UnrealEditor-Cmd` on Linux and `UnrealEditor-Cmd.exe` on Windows with the project's editor closed. No window opens unless you pass `-Gui`, and nothing waits for a click.

## A first move

Preview the proposed layout and review the job report before running the move:

```text
UnrealEditor-Cmd "/path/to/My Project.uproject" -run=AssetMover -Source=/Game/Castle -Destination=/Game/ThirdParty/Castle -Preview -unattended
UnrealEditor-Cmd "/path/to/My Project.uproject" -run=AssetMover -Source=/Game/Castle -Destination=/Game/ThirdParty/Castle -unattended
```

## Options

```text
UnrealEditor-Cmd <Project>.uproject -run=AssetMover -Source=/Game/Castle -Destination=/Game/ThirdParty/Castle
    [-Replace] [-NoBackup] [-DryRun | -Preview] [-Relaunch] [-VerifyProcesses=2] [-WorkerStallMinutes=30] [-IgnoreRunningEditors] [-Gui]

UnrealEditor-Cmd <Project>.uproject -run=AssetMover -Resume=<JobId>
    [-Retry | -RetryPackages=/Game/ThirdParty/Castle/Maps/Demo,/Game/ThirdParty/Castle/M_Stone | -Rollback] [-Gui]

UnrealEditor-Cmd <Project>.uproject -run=AssetMover -Resume=<JobId> -RetryActorsFor=<MapPackageName> [-RetryActorsFile=<path> | -RetryActors=<package,package>]
UnrealEditor-Cmd <Project>.uproject -run=AssetMover -PreviewRollback=<JobId>
UnrealEditor-Cmd <Project>.uproject -run=AssetMover -PlanBatch=<manifest.json>

UnrealEditor-Cmd <Project>.uproject -run=AssetMover -ScanOrphans [-Quarantine]
```

| Option | Meaning |
|---|---|
| `-Replace` | Replace an existing copy at the destination (a [pack update](recovery.md#pack-updates)). |
| `-NoBackup` | Skip the full backup. Per-save snapshots still protect each resave, but the job can't be rolled back. |
| `-DryRun` | Run the preflight checks and inventory for a new single move, writing its job report, inventory, and logs under `Saved/AssetMover/Jobs/` while making no changes to content, backups, or `Config/`. Rejected with `-Batch`, `-ResumeBatch`, `-Job`, `-Resume`, `-Retry`, `-Rollback`, or `-ScanOrphans -Quarantine`. |
| `-Preview` | Read-only job that lists added, retained and removed packages, missing dependencies and outside references. |
| `-DeepCompare` | With `-Preview` only. Also compares the exported objects of every package the replacement keeps, and which project packages import what changed. See [Pack updates](recovery.md#pack-updates). Reads package headers; changes nothing. |
| `-LocalChanges=Warn\|Block\|Allow` | What a Replace does about files changed at the destination since the last move recorded it (default from [Settings](settings.md): `Warn`). Also repeated right before the old destination is deleted. |
| `-Portability=Native\|Win64\|Linux\|Both` | Check the projected destination, backup, snapshot, staging and rollback file names against Windows and/or Linux rules (reserved names, invalid characters, trailing spaces and periods, names that differ only in case, over-long names). Collisions and invalid names block; paths over the length budget warn (`-StrictPathLength` blocks; `-PathLengthBudget=N` sets the budget). The budget stands for Windows' limit: a check against Linux rules alone applies it only with `-StrictPathLength`. Asset Mover never renames anything. |
| `-CheckWriteAccess` | Before anything moves, check that the files the move will change (moved, added, removed, resaved, `DefaultEngine.ini`) can be written. A read-only file that would be deleted, resaved or edited blocks. A dry run only reads file attributes; a real run also checks that the destination folder can be written. |
| `-SourceControl=Off\|Check\|Require` | Read the state of those files from the editor's source control provider, read only. `Check` reports locks and unknown states as warnings; `Require` blocks on them, on read-only files and on an unavailable provider. Nothing is ever checked out, locked, reverted or submitted. |
| `-VerifyActorIdentity` | For World Partition maps: read each map's actors (GUID, package, label, class, whether they are visible to the map and load) with a read-only worker before the move, read them again at the destination afterwards, and report missing, unexpected and duplicate GUIDs and actors that became invisible or no longer load. Map snapshots are kept until each map's check passes. See [Recovery](recovery.md#actor-identity-check). |
| `-MinFreeSpaceGB=N` | Free space to leave on each volume (0 to 4096), overriding the setting. |
| `-PlanBatch=<manifest.json>` | Plan a [batch](#batch-jobs) without running it. See [Planning a batch](#planning-a-batch). |
| `-PreviewRollback=<JobId>` | Show what [Restore from backup](recovery.md#rollback-preview) would do. Read only. |
| `-RetryActorsFor=<Map>` | With `-Resume=<JobId>`: redo the actor files of one map of a finished job. See [Recovery](recovery.md#retrying-actors). |
| `-Relaunch` | Reopen the editor when the job ends. |
| `-VerifyProcesses=N` | Map verification processes, 1 to 4 (default 2). Use 1 on machines with less memory. |
| `-WorkerStallMinutes=N` | Override the [worker idle limit](stuck-processes.md#workers-that-stop-making-progress) for this run, including a resume or batch. Use 1 to 1440 whole minutes. The project default is 30. Log growth alone can extend a step to four times this limit. |
| `-IgnoreRunningEditors` | On Windows and macOS, skip the `UnrealEditor` check when the open editor belongs to another project (`UnrealEditor-Cmd.exe` commandlets on Windows and active Asset Mover workers for this project always block; on Windows, commandlets launched directly through `UnrealEditor.exe` are skipped by this flag, so only pass it once you have confirmed no other process uses this project). On Linux the check already filters to processes using this project, so this flag is ignored. |
| `-Gui` | Show the [progress window](editor.md#the-progress-window). |
| `-Resume`, `-Retry`, `-RetryPackages`, `-Rollback` | See [Recovery](recovery.md). |
| `-ScanOrphans [-Quarantine]` | List actor files whose map no longer exists. Omit `-Quarantine` for a read-only scan. Quarantine is refused with `-Preview` or `-DryRun`. |

## Results

A completed job returns 0, including `dry_run`, `succeeded_with_warnings`, and `rolled_back`. A blocked or failed job returns 1.

Use the job ID from the commandlet output to find these in `Saved/AssetMover/Jobs/<JobId>/`:

- `report.md`: the same summary History shows, then the step table.
- `report.json`: check its `status` and per-package results in automation.
- `progress.json`: while a job runs, the current step and how far it has got, rewritten twice a second. While worker processes run it also has a `workers` array, one entry per process (several during parallel map verification): `worker`, `processId`, `elapsedSeconds`, `secondsSincePackageProgress`, `secondsSinceLogGrowth`, `activity` (`package_progress`, `log_only` or `idle`), `idleLimitSeconds`, `logOnlyLimitSeconds` and `logPath`. A worker without a package progress file (a map resave) counts `secondsSincePackageProgress` from its start. These are observations only; they never change a timeout or when a worker is stopped.
- `logs/`: worker logs.

## Batch jobs

Pass a JSON manifest with `-Batch=<path>`. Jobs run in order under one project lock. Each job writes its own report. The batch writes `Saved/AssetMover/Batches/<batch>/progress.json` with its status, next job, and report paths.

```text
UnrealEditor-Cmd <Project>.uproject -run=AssetMover -Batch="pack-moves.json"
UnrealEditor-Cmd <Project>.uproject -run=AssetMover -ResumeBatch=<BatchId>
```

```json
{
  "warningPolicy": "stop",
  "jobs": [
    {"source": "/Game/Castle", "destination": "/Game/ThirdParty/Castle"},
    {"source": "/Game/Forest", "destination": "/Game/ThirdParty/Forest", "bReplaceExisting": true}
  ]
}
```

`stop` pauses after a job finishes with warnings and returns 1. `continue` advances to the next job. A job failure stops either policy. Use `-ResumeBatch=<BatchId>` after reviewing a warning or correcting a failure (if the current failed slot was rolled back out of band, `-ResumeBatch` retries that slot under a new job ID; slots already advanced past are not rewound). Successful batches return 0.

## Planning a batch

`-PlanBatch=<manifest.json>` reads the same manifest as `-Batch` and simulates its jobs in order against a virtual layout (the folders on disk now, with each job's move applied), without changing the project or starting a batch. It reports:

- a destination that two jobs fill, or that nests inside another job's destination
- a source an earlier job already moved away (a source an earlier job moved *to* is fine)
- a redirect that would chain or clash, checked against `DefaultEngine.ini` plus the redirects the earlier jobs would add
- a Replace with nothing to replace, and Replace without a backup
- another job's assets that import packages a Replace would remove (a warning)
- the disk space the whole batch needs per volume, with every job's backup counted, against the free space and the reserve

The plan is written to `Saved/AssetMover/Plans/<PlanId>/plan.json` and `plan.md`, apart from any batch run. The command returns 0 when there are no conflicts and 1 otherwise.
