# Installation

Asset Mover is an editor plugin for Unreal Engine 5.8.4 and 5.9 ([what was tested](validation.md)). Install it in each project that needs it, under `<Project>/Plugins/AssetMover`.

## Prebuilt (recommended)

Each [release](https://github.com/Playback-Software/asset-mover/releases) has a zip for Win64 and one for Linux, built against the Epic-distributed UE 5.8 engine. They work in Blueprint-only projects, and no compiler is needed.

1. Close the editor.
2. Download the zip for your platform, for example `AssetMover-0.2.0-UE5.8-Win64.zip`.
3. Extract it into your project's `Plugins` folder, so that `<Project>/Plugins/AssetMover/AssetMover.uplugin` exists. Create `Plugins` if the project has none.
4. Open the project. **Tools > Asset Mover** appears once the plugin has loaded. If it is missing, enable **Asset Mover** under **Edit > Plugins** and restart the editor.

The binaries load in any 5.8.x hotfix of the launcher engine, and the Linux build loads in Epic's Linux engine download. An engine you built from source needs a source build, because it has its own build ID. The editor then reports that the module is missing or was built with a different engine version.

## From source

Clone the repository into the project's `Plugins` folder, under the plugin's name:

```text
cd "<Project>/Plugins"
git clone https://github.com/Playback-Software/asset-mover.git AssetMover
```

The editor builds the plugin when the project opens. That requires a C++ toolchain and a project that can compile code:

- **Windows:** Visual Studio 2022 with the **Game development with C++** workload, and the Windows SDK and MSVC versions that UE 5.8 lists in its release notes.
- **Linux:** the clang toolchain that comes with the Linux engine.
- **A Blueprint-only project** has no code to compile with. Use a prebuilt release, or add a C++ class to the project first (**Tools > New C++ Class**).

To build a standalone copy, as the releases do:

```text
RunUAT BuildPlugin -Plugin="<path>/AssetMover.uplugin" -Package="<output>/AssetMover" -TargetPlatforms=Win64 -Rocket
```

Use `RunUAT.bat` on Windows and `RunUAT.sh` on Linux, from `Engine/Build/BatchFiles`, and `-TargetPlatforms=Linux` on Linux. Then copy `<output>/AssetMover` into the project's `Plugins` folder.

## macOS

macOS has not been tested. The code has macOS paths, but no build has been run there, so building from source is at your own risk.

## Updating

Close the editor, delete `<Project>/Plugins/AssetMover`, and install the new version as above. Moves in progress, job reports, backups and quarantined files live in the project's `Saved/AssetMover` folder and are kept. Finish or roll back any unfinished move with the version that started it before updating.

## Removing

Close the editor and delete `<Project>/Plugins/AssetMover`. The package redirects that moves added stay in `Config/DefaultEngine.ini`, so references to the old paths keep working without the plugin. `Saved/AssetMover` holds backups and quarantined files until you delete it.
