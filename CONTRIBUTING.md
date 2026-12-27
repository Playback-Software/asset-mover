# Contributing

Asset Mover rewrites and moves people's content, so changes are reviewed for what they could break in a project, not just whether they compile. Read [How a move works](docs/how-it-works.md) and [Recovery](docs/recovery.md) before changing the pipeline, backups, snapshots or redirects.

Everyone taking part in the project is expected to follow the [Code of Conduct](CODE_OF_CONDUCT.md).

## Reporting a problem

[Open an issue](https://github.com/Playback-Software/asset-mover/issues/new/choose) with:

- the Asset Mover version, the engine version (for example 5.8.4) and the platform;
- the pack you moved, if it is a public Fab or Marketplace pack;
- `report.md` and `report.json` from `<Project>/Saved/AssetMover/Jobs/<JobId>/`, and the logs in that folder if the run failed.

Reports name your project's content paths. Remove anything you don't want public before attaching them.

## Build

You need Unreal Engine 5.8.4 or 5.9 and its C++ toolchain: Visual Studio 2022 on Windows, or the engine's bundled clang on Linux. See [Installation](docs/installation.md#from-source).

Build a standalone package with BuildPlugin. This is how the release zips are made, and it fails on missing includes that a unity build would hide:

```text
# Linux
Engine/Build/BatchFiles/RunUAT.sh BuildPlugin -Plugin=<repo>/AssetMover.uplugin -Package=<out>/AssetMover -TargetPlatforms=Linux -Rocket -StrictIncludes

# Windows (PowerShell; Git Bash mangles the quoting)
Engine\Build\BatchFiles\RunUAT.bat BuildPlugin -Plugin=<repo>\AssetMover.uplugin -Package=<out>\AssetMover -TargetPlatforms=Win64 -Rocket -StrictIncludes
```

Fix every warning. MSVC warns about things clang does not (for example C4459, a local that shadows a global), so build on Windows before relying on a Linux build, or say in the pull request that you could not.

The plugin must build and pass its tests on Unreal Engine 5.8.4 and 5.9. Leave `EngineVersion` out of `AssetMover.uplugin`: an editor of another version skips the plugin when it is set, and `BuildPlugin` adds it to packaged copies.

## Tests

The automation tests live in `Source/AssetMover/Private/Tests`. Run them from a small test project that has the packaged plugin in `Plugins/AssetMover` and nothing else in it, because the tests create and delete folders under `Content` and `Saved/AssetMover`:

```text
UnrealEditor-Cmd /abs/path/TestProject.uproject -ExecCmds="Automation RunTests AssetMover; Quit" -unattended -nopause -nullrhi -NoSplash -ReportExportPath="/abs/path/TestResults"
```

- Use an absolute path to the `.uproject`.
- Check the results in `TestResults/index.json` and count `Test Started` against `Test Completed` in the log. Rerun a missing test on its own (`Automation RunTests AssetMover.Recovery.OwnedRedirects`). Let the automation controller handle `Quit` so it returns the test result. Forcing exit with `-TestExit="Automation Test Queue Empty"` can return 1 even after every test passes on Linux.
- A killed run leaves job folders behind that make later tests fail. Delete `Saved/AssetMover/{Jobs,Backups,Batches,Tests}`, `Content/_AM*` and `Content/__ExternalActors__/_AM*` in the test project before running again.
- `AddExpectedError` patterns are regular expressions: escape parentheses.

Add a test with each fix, next to the tests for the same area. Anything that needs a real move (World Partition maps, rollbacks, the progress window) also needs a manual run on a copy of a project; say in the pull request what you ran and on which platform, and update [Validation](docs/validation.md) if it covers something new.

## Code and docs

- Match the code around you: Unreal naming, tabs, and comments that say why rather than what.
- Code that differs by platform (`#if PLATFORM_WINDOWS` and so on) needs a version for Windows, Linux and macOS, even if macOS is untested.
- The plugin has no dependencies outside the engine. Keep it that way.
- Text people read in the editor, the progress window and `report.md` comes from `AssetMoverText.cpp`. Keep it in plain language and say what to do next.
- Change the docs with the behaviour: `docs/command-line.md` for options and exit codes, `docs/settings.md` for settings.
- Add a line to [CHANGELOG.md](CHANGELOG.md) for anything a user would notice.
- Keep commits focused, with a message that says what changed and why.

## Vulnerabilities

Don't open a public issue or pull request for a security problem. Report it privately as described in [SECURITY.md](SECURITY.md).
