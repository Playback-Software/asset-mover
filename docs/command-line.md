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

UnrealEditor-Cmd <Project>.uproject -run=AssetMover -ScanOrphans [-Quarantine]
```

| Option | Meaning |
|---|---|
| `-Replace` | Replace an existing copy at the destination (a [pack update](recovery.md#pack-updates)). |
| `-NoBackup` | Skip the full backup. Per-save snapshots still protect each resave, but the job can't be rolled back. |
| `-DryRun` | Run the preflight checks and inventory for a new single move, writing its job report, inventory, and logs under `Saved/AssetMover/Jobs/` while making no changes to content, backups, or `Config/`. Rejected with `-Batch`, `-ResumeBatch`, `-Job`, `-Resume`, `-Retry`, `-Rollback`, or `-ScanOrphans -Quarantine`. |
| `-Preview` | Read-only job that lists added, retained and removed packages, missing dependencies and outside references. |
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
- `progress.json`: while a job runs, the current step and how far it has got, rewritten twice a second.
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
