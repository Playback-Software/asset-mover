<p align="center">
  <img src="asset-mover-title.webp" width="720" alt="Asset Mover">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/status-alpha-red" alt="Status: Alpha">
  <img src="https://img.shields.io/badge/Unreal%20Engine-5.8.4%20%7C%205.9-black?logo=unrealengine" alt="Unreal Engine 5.8.4 and 5.9">
  <img src="https://img.shields.io/badge/platform-Win64%20%7C%20Linux-lightgrey" alt="Platforms: Win64 and Linux">
  <img src="https://img.shields.io/badge/type-Editor%20Plugin-purple" alt="Type: Editor Plugin">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue.svg" alt="License: MIT"></a>
</p>

Asset Mover moves a content folder, such as a Fab or Marketplace pack with its demo maps, to a new path without using the Content Browser's move. The editor closes, a separate process does the work while a progress window shows each step, and the editor reopens with a plain-language summary of what changed.

> **Status** · 0.2.0 alpha, on Win64 and Linux. The source is compatible with Unreal Engine 5.8.4 and 5.9. `main` includes unreleased safety fixes verified on Win64 and Linux for both versions (nested symlink/junction rejection, configurable worker stall timeouts, and cross-volume/snapshot recovery). The 0.2.0 release downloads are built for 5.8, so on 5.9 or to use the latest fixes, [build from source](docs/installation.md#from-source). Keep backups enabled for production content. See [Validation](docs/validation.md) for what has been tested.

## Why

Fab and Epic launcher packs install at the path they were authored in, such as `/Game/Castle`, and every package stores the full paths of its references. Moving a pack with the Content Browser loads every map in it, can crash on World Partition maps, leaves external actor files behind and can save broken references. Moving the files on disk instead leaves World Partition maps empty, because each external actor file records its map's original path.

Asset Mover runs the move outside the editor. It backs up the pack, moves the files, adds package redirects, updates the external actor files, resaves the content and verifies that everything loads. See [How a move works](docs/how-it-works.md).

## Features

- **Preflight checks.** Every blocker is reported in plain language before anything changes, with a fix where one exists.
- **Out-of-editor execution.** The editor saves and closes, a progress window tracks each step, and the editor reopens with a summary.
- **Safety guards.** Rejects nested symbolic links and junctions, validates redirects case-sensitively, checks cross-volume copies before cleanup, and stops stalled workers with configurable idle and log-activity timeouts.
- **Recovery.** Each move is backed up and checkpointed. An interrupted move can be resumed, and a finished one rolled back.
- **Pack updates.** **Replace** swaps a moved pack for a newer version. References keep working wherever the vendor kept asset names.
- **Automation.** A command-line interface, batch jobs, and JSON and Markdown reports for scripts and CI.

## Quick start

1. Download the zip for your platform from [Releases](https://github.com/Playback-Software/asset-mover/releases) and extract it so that `<Project>/Plugins/AssetMover/AssetMover.uplugin` exists. Prebuilt binaries work in Blueprint-only projects. To build from source instead, see [Installation](docs/installation.md).
2. Open **Tools > Asset Mover**, or right-click a folder in the Content Browser and choose **Move Safely (Editor Closed)...**.
3. Select the folder to move and its destination (`/Game/ThirdParty/<Folder>` by default), then review the **Checks**.
4. Click **Close editor and move**.

<p align="center">
  <img src="docs/move-tab.webp" width="49%" alt="The Move page with its preflight checks">
  <img src="docs/progress-window.webp" width="49%" alt="The progress window during a move">
</p>
<p align="center"><sub>Left: the Move page and its checks. Right: the progress window while the editor is closed.</sub></p>

No files are deleted during a move. If a move fails or is interrupted, **History** shows the state of the project and offers **Close editor and resume** or **Restore from backup...**.

From the [command line](docs/command-line.md) (preview first, then move):

```text
UnrealEditor-Cmd "My Project.uproject" -run=AssetMover -Source=/Game/Castle -Destination=/Game/ThirdParty/Castle -Preview -unattended
UnrealEditor-Cmd "My Project.uproject" -run=AssetMover -Source=/Game/Castle -Destination=/Game/ThirdParty/Castle -unattended
```

## Documentation

| Guide | Covers |
|---|---|
| [Installation](docs/installation.md) | Prebuilt releases, building from source, updating and removing. |
| [Editor](docs/editor.md) | The Move, History and Cleanup pages, the progress window and new-pack notices. |
| [How a move works](docs/how-it-works.md) | Each step of a move, and known limitations. |
| [Command line](docs/command-line.md) | Options, exit codes, reports and batch jobs. |
| [Recovery and pack updates](docs/recovery.md) | Resume, retry, rollback and replacing a pack. |
| [Settings](docs/settings.md) | Project and per-user settings. |
| [Stuck processes](docs/stuck-processes.md) | Windows shutdown hangs and workers that stop making progress. |
| [Validation](docs/validation.md) | What has been tested, on which platforms. |
| [Performance findings](docs/performance-findings.md) | Codebase audit and ranked optimization opportunities. |
| [Changelog](CHANGELOG.md) | Release notes. |

## Guidelines

- Keep backups enabled. A move without a backup cannot be rolled back. Backups and quarantined files are kept until you remove them.
- Close any editor open on the project before running a command-line move.
- Leave `Package.Relocation` at `0`. When enabled, the engine rewrites unrelated references relative to the move.
- Keep a pack's redirect while anything still references its old path.
- Move each pack once. Moving an already-moved folder is refused, because Unreal follows only one redirect.
- For large packs with long shader compiles, raise **Worker Stall Minutes** in Project Settings or pass `-WorkerStallMinutes=N`.

## Contributing

Bug reports and pull requests are welcome. See [CONTRIBUTING.md](CONTRIBUTING.md), and report security problems privately as described in [SECURITY.md](SECURITY.md). Everyone taking part is expected to follow the [Code of Conduct](CODE_OF_CONDUCT.md).

## License

Released under the MIT License. See [LICENSE](LICENSE).

Unreal and Unreal Engine are trademarks or registered trademarks of Epic Games, Inc. in the United States and elsewhere. Asset Mover is not affiliated with or endorsed by Epic Games.
