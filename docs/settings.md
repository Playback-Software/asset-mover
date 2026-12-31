# Settings

**Project Settings > Plugins > Asset Mover** (`Config/DefaultEditor.ini`, shared by the team):

| Setting | Default | Meaning |
|---|---|---|
| Destination Root | `/Game/ThirdParty` | Folder new packs are moved under. |
| Backup Before Move | on | A replace always backs up. |
| Backup Directory | `Saved/AssetMover/Backups` | Keep it outside `Content`. |
| Worker Stall Minutes | 30 | Minutes without package progress or log growth before a worker stops (1 to 1440). [Log activity alone](stuck-processes.md#workers-that-stop-making-progress) can extend a step to four times this limit. |
| Local Changes | Warn | What a Replace does when files at the destination changed since the last move recorded them: `Warn` lists them in the preview and report, `Block` refuses, `Allow` skips the comparison. A destination with no recorded baseline is reported as unknown and never blocks. Override with `-LocalChanges=`. See [Pack updates](recovery.md#pack-updates). |
| Minimum Free Space GB | 10 | Free space to leave on every volume the job writes to, on top of the most it needs at once (backup, staged copy, snapshots). Preflight refuses a job that would leave less. Asset Mover never deletes backups, quarantines or snapshots to make room. |
| Portability | Native | Whose file naming rules projected paths are checked against: `Native` (the platform running the job), `Win64`, `Linux` or `Both`. Override with `-Portability=`. |
| Path Length Budget | 240 | Longest full path, in characters, a destination, backup, snapshot, staging or rollback file may have before preflight warns. It stands for Windows' limit, so it applies when Windows rules are checked (or with Strict Path Length). |
| Strict Path Length | off | A path over the budget blocks instead of warning. |
| Check Write Access | off | Before anything moves, check that the files the move changes can be written. Override with `-CheckWriteAccess`. |
| Source Control | Off | `Check` reads the state of those files from the editor's source control provider and reports it; `Require` refuses read-only files, files checked out by someone else, and files whose state cannot be read. It never checks out, locks, reverts or submits. Override with `-SourceControl=`. |
| Watch For New Top Level Folders | on | Offer to move newly added folders. |
| Project Folders | empty | Top-level folders that belong to the project and are never offered. |
| Clean Up After Map Removal | on | Quarantine actor files left behind by a deleted or moved map. Folders that still belong to another map (for example `Town/Interior.umap` beside a deleted `Town.umap`) are left alone. |

**Editor Preferences > Plugins > Asset Mover** (per user, in `Saved/Config`):

| Setting | Default | Meaning |
|---|---|---|
| Show Progress Window | on | Show the progress window while the editor is closed for a move. Off: a console window shows the log. Command-line runs show a window only with `-Gui`. |
