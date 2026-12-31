#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "SAssetMoverWindow.h"

class IConsoleObject;

struct FAssetData;
struct FAssetMoverJob;

/**
 * Editor-side behaviour: menus, the Asset Mover tab, the new-folder notice, cleanup after map removal, and reporting
 * finished jobs. The move itself always runs in a separate process, with the editor closed.
 */
class FAssetMoverEditor
{
public:
	void Startup();
	void Shutdown();

	/**
	 * Opens the Asset Mover tab on a page. Argument is a content folder to move for the Move page, or a job id to select
	 * for the History page.
	 */
	static void OpenTab(EAssetMoverPage Page, const FString& Argument = FString());

	/** Project Settings > Plugins > Asset Mover. */
	static void OpenSettings();

	/** Top-level folders under /Game added since Asset Mover first looked, which are probably packs to move. */
	static TArray<FString> GetNewPackFolders();

	/**
	 * Saves dirty work, writes the job, starts the run and asks the editor to close. With bShowWindow the editor waits
	 * until the run's progress window is on screen before closing, and starts it with a console instead if no window
	 * can open.
	 */
	static bool LaunchJob(FAssetMoverJob Job, bool bShowWindow, bool bIgnoreRunningEditors, FText& OutError);

	/**
	 * Same, for an existing job: resume it from where it stopped, or put its pack back from the backup. ExtraArguments are added to the
	 * run's command line: -Retry, -RetryActorsFor=<map> and -RetryActorsFile="<path>" start a retry of a finished job.
	 */
	static bool LaunchExisting(const FString& JobId, bool bRestore, FText& OutError, const FString& ExtraArguments = FString());

private:
	void RegisterMenus();
	void HandleFilesLoaded();
	void HandlePathAdded(const FString& Path);
	void HandleAssetRemoved(const FAssetData& AssetData);
	bool ProcessRemovedMaps(float DeltaTime);
	bool CheckForNewFolders(float DeltaTime);
	void OfferMove(const FString& FolderPath);
	void ShowFinishedJobs();
	static TArray<FString> GetTopLevelCandidates();
	static bool StartRun(const FString& JobId, const FString& RunArguments, const FString& LogName, bool bShowWindow, uint32& OutLaunchedPid, FText& OutError);

	bool bInitialScanDone = false;
	TSet<FString> OfferedThisSession;
	TArray<FString> PendingRemovedMaps;
	FTSTicker::FDelegateHandle RemovedMapsTicker;
	FTSTicker::FDelegateHandle NewFolderTicker;
	FTSTicker::FDelegateHandle FinishedJobsTicker;
	IConsoleObject* OpenCommand = nullptr;
};
