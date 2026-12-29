# Settings

**Project Settings > Plugins > Asset Mover** (`Config/DefaultEditor.ini`, shared by the team):

| Setting | Default | Meaning |
|---|---|---|
| Destination Root | `/Game/ThirdParty` | Folder new packs are moved under. |
| Backup Before Move | on | A replace always backs up. |
| Backup Directory | `Saved/AssetMover/Backups` | Keep it outside `Content`. |
| Worker Stall Minutes | 30 | Minutes without package progress or log growth before a worker stops (1 to 1440). [Log activity alone](stuck-processes.md#workers-that-stop-making-progress) can extend a step to four times this limit. |
| Watch For New Top Level Folders | on | Offer to move newly added folders. |
| Project Folders | empty | Top-level folders that belong to the project and are never offered. |
| Clean Up After Map Removal | on | Quarantine actor files left behind by a deleted or moved map. Folders that still belong to another map (for example `Town/Interior.umap` beside a deleted `Town.umap`) are left alone. |

**Editor Preferences > Plugins > Asset Mover** (per user, in `Saved/Config`):

| Setting | Default | Meaning |
|---|---|---|
| Show Progress Window | on | Show the progress window while the editor is closed for a move. Off: a console window shows the log. Command-line runs show a window only with `-Gui`. |
