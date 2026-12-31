#pragma once

#include "CoreMinimal.h"
#include "AssetMoverTypes.h"
#include "Engine/DeveloperSettings.h"
#include "AssetMoverSettings.generated.h"

/** Project-wide Asset Mover settings, stored in Config/DefaultEditor.ini. */
UCLASS(config = Editor, defaultconfig, meta = (DisplayName = "Asset Mover"))
class ASSETMOVER_API UAssetMoverSettings : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	UAssetMoverSettings();

	/** Content path new packs are moved under, for example /Game/ThirdParty. */
	UPROPERTY(config, EditAnywhere, Category = "Moving")
	FString DestinationRoot;

	/** Copy each pack, and anything it replaces, to the backup folder before moving it. A replace always requires a backup. */
	UPROPERTY(config, EditAnywhere, Category = "Moving")
	bool bBackupBeforeMove = true;

	/** Where backups are written. Empty means <Project>/Saved/AssetMover/Backups. Use a folder outside Content. */
	UPROPERTY(config, EditAnywhere, Category = "Moving")
	FDirectoryPath BackupDirectory;

	/** Minutes a worker can go without package progress or log growth. Log output alone can extend a step to four times this limit. */
	UPROPERTY(config, EditAnywhere, Category = "Moving", meta = (ClampMin = "1", ClampMax = "1440"))
	int32 WorkerStallMinutes = 30;

	/**
	 * What a Replace does when files at the destination changed since the last move recorded them. Warn lists them in the preview and
	 * report, Block refuses, Allow skips the comparison. A destination with no recorded baseline is reported as unknown, never blocked.
	 * Override per run with -LocalChanges=Warn|Block|Allow.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Moving")
	EAssetMoverLocalChangesPolicy LocalChanges = EAssetMoverLocalChangesPolicy::Warn;

	/** Which platforms' file naming rules projected paths are checked against. Native is the platform running the job. Override with -Portability=Native|Win64|Linux|Both. */
	UPROPERTY(config, EditAnywhere, Category = "Portability")
	EAssetMoverPortabilityTarget Portability = EAssetMoverPortabilityTarget::Native;

	/** Longest full path, in characters, that a destination, backup, snapshot or staging file may have before preflight warns. */
	UPROPERTY(config, EditAnywhere, Category = "Portability", meta = (ClampMin = "64", ClampMax = "32000"))
	int32 PathLengthBudget = 240;

	/** Treat a path over the budget as a problem instead of a warning. */
	UPROPERTY(config, EditAnywhere, Category = "Portability")
	bool bStrictPathLength = false;

	/** Check that the files a move changes can be written, before anything is touched. Override with -CheckWriteAccess. */
	UPROPERTY(config, EditAnywhere, Category = "Write access")
	bool bCheckWriteAccess = false;

	/** Whether preflight reads the source control state of the files it will change. It never checks out, locks, reverts or submits. Override with -SourceControl=Off|Check|Require. */
	UPROPERTY(config, EditAnywhere, Category = "Write access")
	EAssetMoverSourceControlMode SourceControl = EAssetMoverSourceControlMode::Off;

	/**
	 * Free space, in gigabytes, to leave on every volume the job writes to, on top of the most it needs at once (backup, copies,
	 * snapshots). Asset Mover never deletes backups, quarantines or snapshots to make room.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Moving", meta = (ClampMin = "0", ClampMax = "4096"))
	int32 MinimumFreeSpaceGB = 10;

	/** Offer to move new top-level content folders, such as a pack the launcher or Fab just added. */
	UPROPERTY(config, EditAnywhere, Category = "New folders")
	bool bWatchForNewTopLevelFolders = true;

	/** Top-level folders under /Game that belong to the project and are never offered for moving (folder names, not paths). */
	UPROPERTY(config, EditAnywhere, Category = "New folders")
	TArray<FString> ProjectFolders;

	/** After a map is deleted or moved, quarantine the actor and object files the editor left behind for it. */
	UPROPERTY(config, EditAnywhere, Category = "Actor files")
	bool bCleanUpAfterMapRemoval = true;

	/** Destination root without a trailing slash, falling back to /Game/ThirdParty. */
	FString GetDestinationRoot() const;

	/** Absolute backup folder. */
	FString GetBackupDirectory() const;
};

/**
 * Your own Asset Mover preferences, stored per user (Saved/Config), so each person on a team chooses for themselves.
 * Shown under Editor Preferences > Plugins > Asset Mover.
 */
UCLASS(config = EditorPerProjectUserSettings, meta = (DisplayName = "Asset Mover"))
class ASSETMOVER_API UAssetMoverUserSettings : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	UAssetMoverUserSettings();

	virtual FName GetContainerName() const override { return TEXT("Editor"); }

	/**
	 * While the editor is closed for a move, show a window with each step, its progress and, at the end, what to look at.
	 * Turn this off to see the console instead. Command-line runs show the window only when given -Gui, so scripts and
	 * agents never get one.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Progress")
	bool bShowProgressWindow = true;
};

/** Per-user record of the top-level folders already seen, so only folders added later are offered. */
UCLASS(config = EditorPerProjectUserSettings)
class ASSETMOVER_API UAssetMoverUserState : public UObject
{
	GENERATED_BODY()

public:
	/** False until the first editor session records the folders that already exist. */
	UPROPERTY(config)
	bool bBaselineCaptured = false;

	/** Folder names under /Game that have been seen or dismissed. */
	UPROPERTY(config)
	TArray<FString> KnownTopLevelFolders;
};
