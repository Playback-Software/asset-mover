#include "AssetMoverEditor.h"

#include "AssetMoverCore.h"
#include "AssetMoverLog.h"
#include "AssetMoverSettings.h"
#include "AssetMoverTypes.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ContentBrowserMenuContexts.h"
#include "Engine/Engine.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "FileHelpers.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Docking/TabManager.h"
#include "HAL/IConsoleManager.h"
#include "ISettingsModule.h"
#include "Misc/ScopedSlowTask.h"
#include "AssetMoverText.h"
#include "Widgets/Docking/SDockTab.h"
#include "Framework/Notifications/NotificationManager.h"
#include "HAL/PlatformProcess.h"
#include "Interfaces/IMainFrameModule.h"
#include "Misc/MessageDialog.h"
#include "Misc/PackageName.h"
#include "ToolMenus.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Widgets/SWindow.h"

#if PLATFORM_LINUX
#include <signal.h>
#endif

#define LOCTEXT_NAMESPACE "AssetMover"

namespace
{
	IAssetRegistry& GetAssetRegistry()
	{
		return FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	}

	void Notify(const FText& Text, SNotificationItem::ECompletionState State, float ExpireSeconds = 6.f)
	{
		FNotificationInfo Info(Text);
		Info.ExpireDuration = ExpireSeconds;
		Info.bUseLargeFont = false;
		if (TSharedPtr<SNotificationItem> Item = FSlateNotificationManager::Get().AddNotification(Info))
		{
			Item->SetCompletionState(State);
		}
	}

	const FName TabName(TEXT("AssetMover"));
	TWeakPtr<SAssetMoverWindow> OpenWindow;
	FTSTicker::FDelegateHandle CloseWatchdogTicker;

	void StopLaunchedProcess(const FString& JobDir, uint32 ProcessId, FProcHandle& Process)
	{
		if (ProcessId > 0)
		{
			AssetMover::WriteTextAtomically(JobDir / FString::Printf(TEXT("launch-cancelled-%u"), ProcessId), TEXT("cancelled"));
		}
		FPlatformProcess::TerminateProc(Process, true);
		const double WaitStart = FPlatformTime::Seconds();
		while (FPlatformProcess::IsProcRunning(Process) && FPlatformTime::Seconds() - WaitStart < 2.0)
		{
			FPlatformProcess::Sleep(0.05f);
		}
#if PLATFORM_LINUX
		if (ProcessId > 0 && FPlatformProcess::IsProcRunning(Process))
		{
			kill(static_cast<pid_t>(ProcessId), SIGKILL);
			const double KillStart = FPlatformTime::Seconds();
			while (FPlatformProcess::IsProcRunning(Process) && FPlatformTime::Seconds() - KillStart < 2.0)
			{
				FPlatformProcess::Sleep(0.05f);
			}
		}
#endif
	}

	bool HasMatchingPidMarker(const FString& Path, uint32 ExpectedPid, FProcHandle& Process)
	{
		FString Recorded;
		return FPlatformProcess::IsProcRunning(Process)
			&& FFileHelper::LoadFileToString(Recorded, *Path, FFileHelper::EHashOptions::None, FILEREAD_Silent)
			&& Recorded.TrimStartAndEnd() == FString::Printf(TEXT("%u"), ExpectedPid);
	}

	/**
	 * If RequestCloseEditor() is vetoed/cancelled and the editor stays open, cancel the waiting run.
	 * While the engine has deferred closing (CLOSE_SLATE_MAINFRAME, saving, GC, loading, or slow task), keep waiting.
	 */
	void ArmCloseWatchdog(const FString& JobDir, uint32 LaunchedPid)
	{
		if (CloseWatchdogTicker.IsValid())
		{
			FTSTicker::GetCoreTicker().RemoveTicker(CloseWatchdogTicker);
			CloseWatchdogTicker.Reset();
		}
		if (LaunchedPid == 0)
		{
			return;
		}
		CloseWatchdogTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([JobDir, LaunchedPid](float)
		{
			if (IsEngineExitRequested())
			{
				CloseWatchdogTicker.Reset();
				return false;
			}
			const bool bCloseDeferred = (GEngine
				&& (GEngine->DeferredCommands.Contains(TEXT("CLOSE_SLATE_MAINFRAME"))
					|| GEngine->DeferredCommands.Contains(TEXT("QUIT_EDITOR"))))
				|| UE::IsSavingPackage() || IsGarbageCollecting() || IsLoading() || GIsSlowTask;
			if (bCloseDeferred)
			{
				return true;
			}
			CloseWatchdogTicker.Reset();
			const FString CancelPath = JobDir / FString::Printf(TEXT("launch-cancelled-%u"), LaunchedPid);
			bool bStopped = AssetMover::WriteTextAtomically(CancelPath, TEXT("editor close cancelled"));
			if (!bStopped)
			{
				FProcHandle Child = FPlatformProcess::OpenProcess(LaunchedPid);
				if (Child.IsValid())
				{
					FPlatformProcess::TerminateProc(Child, true);
					const double WaitStart = FPlatformTime::Seconds();
					while (AssetMover::GetProcessState(LaunchedPid) != AssetMover::EProcessState::Gone
						&& FPlatformTime::Seconds() - WaitStart < 2.0)
					{
						FPlatformProcess::Sleep(0.05f);
					}
#if PLATFORM_LINUX
					if (AssetMover::GetProcessState(LaunchedPid) != AssetMover::EProcessState::Gone)
					{
						kill(static_cast<pid_t>(LaunchedPid), SIGKILL);
						const double KillStart = FPlatformTime::Seconds();
						while (AssetMover::GetProcessState(LaunchedPid) != AssetMover::EProcessState::Gone
							&& FPlatformTime::Seconds() - KillStart < 2.0)
						{
							FPlatformProcess::Sleep(0.05f);
						}
					}
#endif
					bStopped = AssetMover::GetProcessState(LaunchedPid) == AssetMover::EProcessState::Gone;
					FPlatformProcess::CloseProc(Child);
				}
				else
				{
					bStopped = AssetMover::GetProcessState(LaunchedPid) == AssetMover::EProcessState::Gone;
				}
			}
			if (bStopped)
			{
				Notify(LOCTEXT("CloseCancelled", "Editor close was cancelled, so the Asset Mover run was stopped."), SNotificationItem::CS_None);
			}
			else
			{
				Notify(FText::Format(LOCTEXT("CloseCancelFailed", "Editor close was cancelled, but Asset Mover process {0} could not be stopped automatically. End it before closing the editor."),
					FText::AsNumber(LaunchedPid)), SNotificationItem::CS_Fail, 15.f);
			}
			return false;
		}), 1.f);
	}

	/** Top-level folders that are system folders or the destination root, never offered for moving. */
	bool IsReservedTopLevelFolder(const FString& FolderName)
	{
		const FString DestinationRoot = GetDefault<UAssetMoverSettings>()->GetDestinationRoot();
		return FolderName.StartsWith(TEXT("__"))
			|| FolderName.Equals(TEXT("Developers"), ESearchCase::IgnoreCase)
			|| FolderName.Equals(TEXT("Collections"), ESearchCase::IgnoreCase)
			|| AssetMover::IsUnderContentPath(DestinationRoot, TEXT("/Game/") + FolderName);
	}
}

void FAssetMoverEditor::Startup()
{
	UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateRaw(this, &FAssetMoverEditor::RegisterMenus));

	FGlobalTabmanager::Get()->RegisterNomadTabSpawner(TabName, FOnSpawnTab::CreateLambda([](const FSpawnTabArgs&)
	{
		TSharedRef<SAssetMoverWindow> Window = SNew(SAssetMoverWindow);
		OpenWindow = Window;
		return SNew(SDockTab).TabRole(ETabRole::NomadTab)[ Window ];
	}))
	.SetDisplayName(LOCTEXT("TabTitle", "Asset Mover"))
	.SetTooltipText(LOCTEXT("TabTooltip", "Move content folders safely, see past moves, and clean up."))
	.SetIcon(FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.FolderOpen"))
	.SetMenuType(ETabSpawnerMenuType::Hidden);

	OpenCommand = IConsoleManager::Get().RegisterConsoleCommand(TEXT("AssetMover.Open"),
		TEXT("Opens the Asset Mover tab. AssetMover.Open [Move|History|Cleanup] [/Game/Folder to move, or a job id]"),
		FConsoleCommandWithArgsDelegate::CreateLambda([](const TArray<FString>& Args)
		{
			EAssetMoverPage Page = EAssetMoverPage::Move;
			if (Args.Num() > 0)
			{
				Page = Args[0].Equals(TEXT("History"), ESearchCase::IgnoreCase) ? EAssetMoverPage::History
					: Args[0].Equals(TEXT("Cleanup"), ESearchCase::IgnoreCase) ? EAssetMoverPage::Cleanup : EAssetMoverPage::Move;
			}
			OpenTab(Page, Args.Num() > 1 ? Args[1] : FString());
		}));

	IAssetRegistry& AssetRegistry = GetAssetRegistry();
	if (AssetRegistry.IsLoadingAssets())
	{
		AssetRegistry.OnFilesLoaded().AddRaw(this, &FAssetMoverEditor::HandleFilesLoaded);
	}
	else
	{
		HandleFilesLoaded();
	}
	AssetRegistry.OnPathAdded().AddRaw(this, &FAssetMoverEditor::HandlePathAdded);
	AssetRegistry.OnAssetRemoved().AddRaw(this, &FAssetMoverEditor::HandleAssetRemoved);

	FinishedJobsTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([this](float)
	{
		ShowFinishedJobs();
		FinishedJobsTicker.Reset();
		return false;
	}), 5.f);
}

void FAssetMoverEditor::Shutdown()
{
	if (CloseWatchdogTicker.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(CloseWatchdogTicker);
		CloseWatchdogTicker.Reset();
	}
	for (FTSTicker::FDelegateHandle* Handle : { &RemovedMapsTicker, &NewFolderTicker, &FinishedJobsTicker })
	{
		if (Handle->IsValid())
		{
			FTSTicker::GetCoreTicker().RemoveTicker(*Handle);
			Handle->Reset();
		}
	}

	if (FModuleManager::Get().IsModuleLoaded(TEXT("AssetRegistry")))
	{
		IAssetRegistry& AssetRegistry = GetAssetRegistry();
		AssetRegistry.OnFilesLoaded().RemoveAll(this);
		AssetRegistry.OnPathAdded().RemoveAll(this);
		AssetRegistry.OnAssetRemoved().RemoveAll(this);
	}

	if (OpenCommand)
	{
		IConsoleManager::Get().UnregisterConsoleObject(OpenCommand);
		OpenCommand = nullptr;
	}
	if (FSlateApplication::IsInitialized())
	{
		FGlobalTabmanager::Get()->UnregisterNomadTabSpawner(TabName);
	}

	UToolMenus::UnRegisterStartupCallback(this);
	UToolMenus::UnregisterOwner(this);
}

void FAssetMoverEditor::RegisterMenus()
{
	FToolMenuOwnerScoped OwnerScoped(this);

	if (UToolMenu* FolderMenu = UToolMenus::Get()->ExtendMenu(TEXT("ContentBrowser.FolderContextMenu")))
	{
		FolderMenu->AddDynamicSection(TEXT("AssetMover"), FNewToolMenuDelegate::CreateLambda([](UToolMenu* Menu)
		{
			const UContentBrowserFolderContext* Context = Menu->FindContext<UContentBrowserFolderContext>();
			if (!Context || Context->GetSelectedPackagePaths().Num() != 1)
			{
				return;
			}
			const FString Path = Context->GetSelectedPackagePaths()[0];
			FString Mount, Relative;
			if (!AssetMover::SplitMount(Path, Mount, Relative) || Relative.IsEmpty())
			{
				return;
			}
			FToolMenuSection& Section = Menu->AddSection(TEXT("AssetMover"), LOCTEXT("SectionLabel", "Asset Mover"));
			Section.AddMenuEntry(
				TEXT("AssetMoverMoveFolder"),
				LOCTEXT("MoveFolder", "Move Safely (Editor Closed)..."),
				LOCTEXT("MoveFolderTooltip", "Move this folder, its maps and their actor files to a new path with the editor closed: checks first, a backup, a permanent redirect for the old path, and a check of the result."),
				FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.FolderOpen"),
				FUIAction(FExecuteAction::CreateLambda([Path]() { FAssetMoverEditor::OpenTab(EAssetMoverPage::Move, Path); })));
		}));
	}

	if (UToolMenu* ToolsMenu = UToolMenus::Get()->ExtendMenu(TEXT("LevelEditor.MainMenu.Tools")))
	{
		FToolMenuSection& Section = ToolsMenu->FindOrAddSection(TEXT("AssetMover"), LOCTEXT("ToolsSection", "Asset Mover"));
		Section.AddMenuEntry(
			TEXT("AssetMoverOpen"),
			LOCTEXT("OpenTab", "Asset Mover"),
			LOCTEXT("OpenTabTooltip", "Move content folders safely, see past moves and their reports, and clean up leftover actor files."),
			FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.FolderOpen"),
			FUIAction(FExecuteAction::CreateLambda([]() { FAssetMoverEditor::OpenTab(EAssetMoverPage::Move); })));
	}
}

void FAssetMoverEditor::OpenTab(EAssetMoverPage Page, const FString& Argument)
{
	FGlobalTabmanager::Get()->TryInvokeTab(TabName);
	const TSharedPtr<SAssetMoverWindow> Window = OpenWindow.Pin();
	if (!Window)
	{
		return;
	}
	if (Page == EAssetMoverPage::Move && !Argument.IsEmpty())
	{
		Window->ShowMove(Argument);
	}
	else if (Page == EAssetMoverPage::History && !Argument.IsEmpty())
	{
		Window->ShowJob(Argument);
	}
	else
	{
		Window->ShowPage(Page);
	}
}

void FAssetMoverEditor::OpenSettings()
{
	FModuleManager::LoadModuleChecked<ISettingsModule>(TEXT("Settings")).ShowViewer(TEXT("Project"), TEXT("Plugins"), TEXT("AssetMoverSettings"));
}

TArray<FString> FAssetMoverEditor::GetTopLevelCandidates()
{
	const UAssetMoverSettings* Settings = GetDefault<UAssetMoverSettings>();
	IAssetRegistry& AssetRegistry = GetAssetRegistry();
	TArray<FString> TopLevel;
	AssetRegistry.GetSubPaths(TEXT("/Game"), TopLevel, false);

	TArray<FString> Candidates;
	for (const FString& Path : TopLevel)
	{
		const FString Name = FPaths::GetCleanFilename(Path);
		const bool bProjectFolder = Settings->ProjectFolders.ContainsByPredicate([&Name](const FString& Folder) { return Folder.Equals(Name, ESearchCase::IgnoreCase); });
		if (bProjectFolder || IsReservedTopLevelFolder(Name) || !AssetRegistry.HasAssets(FName(*Path), true))
		{
			continue;
		}
		Candidates.Add(Name);
	}
	return Candidates;
}

TArray<FString> FAssetMoverEditor::GetNewPackFolders()
{
	const UAssetMoverUserState* State = GetDefault<UAssetMoverUserState>();
	TArray<FString> Folders;
	if (!State->bBaselineCaptured)
	{
		return Folders;
	}
	for (const FString& Name : GetTopLevelCandidates())
	{
		if (!State->KnownTopLevelFolders.ContainsByPredicate([&Name](const FString& Folder) { return Folder.Equals(Name, ESearchCase::IgnoreCase); }))
		{
			Folders.Add(TEXT("/Game/") + Name);
		}
	}
	return Folders;
}

bool FAssetMoverEditor::LaunchJob(FAssetMoverJob Job, bool bShowWindow, bool bIgnoreRunningEditors, FText& OutError)
{
	FString Error;
	if (!AssetMover::ValidateMove(Job.Source, Job.Destination, Error))
	{
		OutError = FText::FromString(Error);
		return false;
	}

	if (!FEditorFileUtils::SaveDirtyPackages(true, true, true))
	{
		OutError = LOCTEXT("SaveCancelled", "Nothing was moved because saving was cancelled.");
		return false;
	}

	Job.WaitForPid = static_cast<int64>(FPlatformProcess::GetCurrentProcessId());
	const FString JobDir = AssetMover::GetJobDirectory(Job.JobId);
	const FString JobPath = JobDir / TEXT("job.json");
	IFileManager::Get().MakeDirectory(*(JobDir / TEXT("logs")), true);
	if (!AssetMover::SaveJson(Job, JobPath))
	{
		OutError = FText::Format(LOCTEXT("JobWriteFailed", "Could not write {0}."), FText::FromString(JobPath));
		return false;
	}

	const FString Arguments = FString::Printf(TEXT("-Job=\"%s\"%s"), *JobPath, bIgnoreRunningEditors ? TEXT(" -IgnoreRunningEditors") : TEXT(""));
	uint32 LaunchedPid = 0;
	if (!StartRun(Job.JobId, Arguments, TEXT("run"), bShowWindow, LaunchedPid, OutError))
	{
		return false;
	}
	UE_LOG(LogAssetMover, Display, TEXT("Asset Mover job %s started; closing the editor so it can move %s."), *Job.JobId, *Job.Source);
	ArmCloseWatchdog(JobDir, LaunchedPid);
	IMainFrameModule::Get().RequestCloseEditor();
	return true;
}

bool FAssetMoverEditor::LaunchExisting(const FString& JobId, bool bRestore, FText& OutError, const FString& ExtraArguments)
{
	if (AssetMover::IsJobRunning(JobId))
	{
		OutError = LOCTEXT("StillRunning", "This move is still running.");
		return false;
	}
	if (!bRestore)
	{
		// Preflight refuses an unmoved job while an overlapping rollback is unfinished; say so before the editor closes.
		FAssetMoverReport ExistingReport;
		if (AssetMover::LoadJson(ExistingReport, AssetMover::GetJobDirectory(JobId) / TEXT("report.json")))
		{
			const FAssetMoverStage* MoveStage = ExistingReport.Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("Move"); });
			// Every unfinished move, as in Preflight: a v0.1.0 "stopped" Move may never have run.
			const bool bMoveDone = MoveStage && MoveStage->Status == TEXT("done");
			if (!bMoveDone)
			{
				const FString Blocking = AssetMover::FindInterruptedRollbackOverlap(ExistingReport.Job.Source, ExistingReport.Job.Destination, JobId, &ExistingReport);
				if (!Blocking.IsEmpty())
				{
					OutError = FText::Format(LOCTEXT("RollbackUnfinished", "The rollback of job {0} touches these folders and stopped part way. Run its rollback again first; if its report is missing or damaged, repair or delete {1}. If it moved a plugin's content, enable that plugin first."), FText::FromString(Blocking), FText::FromString(AssetMover::GetJobDirectory(Blocking)));
					return false;
				}
			}
		}
	}
	if (!FEditorFileUtils::SaveDirtyPackages(true, true, true))
	{
		OutError = LOCTEXT("SaveCancelledExisting", "Nothing was started because saving was cancelled.");
		return false;
	}

	// The run refuses to start while another editor is open, unless that editor is on a different project.
	bool bIgnoreRunningEditors = false;
	FString ActiveChildInfo;
	if (AssetMover::HasAnyRunningJobChild(&ActiveChildInfo))
	{
		OutError = FText::Format(LOCTEXT("WorkerStillRunning", "An Asset Mover worker for this project is still running ({0}). Wait for it to finish, then try again."),
			FText::FromString(ActiveChildInfo));
		return false;
	}
	if (AssetMover::IsAnyEditorRunning())
	{
#if PLATFORM_LINUX
		OutError = LOCTEXT("SameProjectEditorRunning", "Another Unreal Editor or commandlet is open on this project. Close it first, then try again.");
		return false;
#else
		if (AssetMover::IsAnyCommandletProcessRunning())
		{
			OutError = LOCTEXT("CommandletRunning", "An Unreal commandlet (UnrealEditor-Cmd.exe) is running on this project, or its project cannot be read. Wait for it to finish, then try again.");
			return false;
		}
		const EAppReturnType::Type Answer = FMessageDialog::Open(EAppMsgType::YesNoCancel,
			LOCTEXT("OtherEditorOpen", "Another Unreal Editor is open, and its command line does not say which project it has open. An editor open on this project would overwrite the moved files.\n\nIs it a different project?\n\nYes: carry on.\nNo: close it first, then try again."),
			LOCTEXT("OtherEditorTitle", "Asset Mover"));
		if (Answer != EAppReturnType::Yes)
		{
			OutError = LOCTEXT("CloseOtherEditor", "Nothing was started. Close the other editor, then try again.");
			return false;
		}
		bIgnoreRunningEditors = true;
#endif
	}

	const FString Arguments = FString::Printf(TEXT("-Resume=%s%s -Relaunch%s%s"), *JobId, bRestore ? TEXT(" -Rollback") : TEXT(""),
		bIgnoreRunningEditors ? TEXT(" -IgnoreRunningEditors") : TEXT(""), ExtraArguments.IsEmpty() || bRestore ? TEXT("") : *(TEXT(" ") + ExtraArguments));
	const bool bRetry = !ExtraArguments.IsEmpty() && !bRestore;
	const FString LogName = FString::Printf(TEXT("%s-%s"), bRestore ? TEXT("rollback") : bRetry ? TEXT("retry") : TEXT("resume"), *FDateTime::UtcNow().ToString(TEXT("%Y%m%d-%H%M%S")));
	uint32 LaunchedPid = 0;
	if (!StartRun(JobId, Arguments, LogName, GetDefault<UAssetMoverUserSettings>()->bShowProgressWindow, LaunchedPid, OutError))
	{
		return false;
	}
	UE_LOG(LogAssetMover, Display, TEXT("Asset Mover job %s: %s started; closing the editor."), *JobId, bRestore ? TEXT("restore") : TEXT("resume"));
	ArmCloseWatchdog(AssetMover::GetJobDirectory(JobId), LaunchedPid);
	IMainFrameModule::Get().RequestCloseEditor();
	return true;
}

bool FAssetMoverEditor::StartRun(const FString& JobId, const FString& RunArguments, const FString& LogName, bool bShowWindow, uint32& OutLaunchedPid, FText& OutError)
{
	OutLaunchedPid = 0;
	const FString JobDir = AssetMover::GetJobDirectory(JobId);
	const FString Arguments = RunArguments + FString::Printf(TEXT(" -WaitForPid=%u"), FPlatformProcess::GetCurrentProcessId());
	const FString ReadyPath = JobDir / TEXT("window-ready");
	const FString FailedPath = JobDir / TEXT("window-failed");
	const FString LockAcquiredPath = JobDir / TEXT("lock-acquired");
	const FString LockFailedPath = JobDir / TEXT("lock-failed");

	auto ClearHandshakeFiles = [&]() -> bool
	{
		IFileManager& Files = IFileManager::Get();
		for (const FString& Path : { ReadyPath, FailedPath, LockAcquiredPath, LockFailedPath })
		{
			if (Files.FileExists(*Path) && !Files.Delete(*Path, false, true, true))
			{
				OutError = FText::Format(LOCTEXT("ClearHandshakeFailed", "Could not clear stale status file {0}."), FText::FromString(Path));
				return false;
			}
		}
		// Remove stale launch-cancelled-<pid> markers from already-exited processes BEFORE launching a new child
		// (so a live cancel marker for a newly launched process is never deleted, and PID reuse cannot falsely cancel).
		TArray<FString> CancelFiles;
		Files.FindFiles(CancelFiles, *(JobDir / TEXT("launch-cancelled-*")), true, false);
		for (const FString& Name : CancelFiles)
		{
			const FString Suffix = Name.Mid(FCString::Strlen(TEXT("launch-cancelled-")));
			const uint64 Pid = FCString::Strtoui64(*Suffix, nullptr, 10);
			if (Pid == 0 || Pid > MAX_uint32 || AssetMover::GetProcessState(static_cast<uint32>(Pid)) == AssetMover::EProcessState::Gone)
			{
				const FString CancelPath = JobDir / Name;
				if (!Files.Delete(*CancelPath, false, true, true))
				{
					OutError = FText::Format(LOCTEXT("ClearHandshakeFailed", "Could not clear stale status file {0}."), FText::FromString(CancelPath));
					return false;
				}
			}
		}
		return true;
	};

	uint32 ProcessId = 0;
	FProcHandle Process;
	FString Error;

	if (bShowWindow)
	{
		if (!ClearHandshakeFiles())
		{
			return false;
		}
		if (AssetMover::LaunchRun(JobId, Arguments, true, LogName + TEXT(".log"), ProcessId, Process, Error))
		{
			// The editor closes only once the launched process is still alive and wrote window-ready with its own PID.
			bool bReady = false;
			bool bCancelled = false;
			bool bLockFailed = false;
			bool bTimedOut = false;
			{
				// The bar is time against the limit: starting a headless editor takes from seconds to a few minutes.
				constexpr double TimeLimit = 180.0;
				FScopedSlowTask Task(static_cast<float>(TimeLimit), LOCTEXT("OpeningWindow", "Opening the progress window..."));
				Task.MakeDialog(true);
				const double Start = FPlatformTime::Seconds();
				double Shown = 0.0;
				for (;;)
				{
					if (HasMatchingPidMarker(ReadyPath, ProcessId, Process))
					{
						bReady = true;
						break;
					}
					if (FPaths::FileExists(LockFailedPath))
					{
						bLockFailed = true;
						break;
					}
					if (FPaths::FileExists(FailedPath) || !FPlatformProcess::IsProcRunning(Process))
					{
						bLockFailed = FPaths::FileExists(LockFailedPath);
						break;
					}
					if (Task.ShouldCancel())
					{
						bCancelled = true;
						StopLaunchedProcess(JobDir, ProcessId, Process);
						break;
					}
					const double Elapsed = FPlatformTime::Seconds() - Start;
					if (Elapsed > TimeLimit)
					{
						bTimedOut = true;
						StopLaunchedProcess(JobDir, ProcessId, Process);
						break;
					}
					Task.EnterProgressFrame(static_cast<float>(FMath::Min(Elapsed, TimeLimit - 1.0) - Shown));
					Shown = FMath::Min(Elapsed, TimeLimit - 1.0);
					FPlatformProcess::Sleep(0.1f);
				}
			}
			if (!bReady && !bCancelled && !bLockFailed && !bTimedOut && FPlatformProcess::IsProcRunning(Process))
			{
				const double ExitWaitStart = FPlatformTime::Seconds();
				while (AssetMover::GetProcessState(ProcessId) != AssetMover::EProcessState::Gone
					&& FPlatformTime::Seconds() - ExitWaitStart < 5.0)
				{
					FPlatformProcess::Sleep(0.05f);
				}
			}
			const bool bStillRunning = FPlatformProcess::IsProcRunning(Process);
			FPlatformProcess::CloseProc(Process);
			if (bReady && bStillRunning)
			{
				OutLaunchedPid = ProcessId;
				return true;
			}
			if (bCancelled)
			{
				OutError = LOCTEXT("Cancelled", "Cancelled. Nothing was changed.");
				return false;
			}
			if (bLockFailed)
			{
				FString Reason;
				FFileHelper::LoadFileToString(Reason, *LockFailedPath);
				OutError = FText::FromString(Reason.IsEmpty()
					? FString(TEXT("Another Asset Mover operation is holding this project's lock. Wait for it to finish, then try again."))
					: Reason);
				return false;
			}
			if (bTimedOut && bStillRunning)
			{
				OutError = LOCTEXT("WindowTimedOutStillRunning", "The progress window timed out and its process is still shutting down. Nothing was changed; wait a moment and try again.");
				return false;
			}
			FString Reason;
			FFileHelper::LoadFileToString(Reason, *FailedPath);
			UE_LOG(LogAssetMover, Warning, TEXT("The progress window did not open (%s). Starting the run with a console instead."),
				Reason.IsEmpty() ? TEXT("the run ended or did not answer") : *Reason);
		}
		else
		{
			UE_LOG(LogAssetMover, Warning, TEXT("%s Starting the run with a console instead."), *Error);
		}
	}

	if (!ClearHandshakeFiles())
	{
		return false;
	}
	if (!AssetMover::LaunchRun(JobId, Arguments, false, LogName + (bShowWindow ? TEXT("-console.log") : TEXT(".log")), ProcessId, Process, Error))
	{
		OutError = FText::FromString(Error);
		return false;
	}

	// Wait for the console run to prove it is alive and holds the project lock before closing the editor.
	// Do not impose a hard timeout while the process is still starting (large projects can take several minutes);
	// the dialog stays cancellable throughout.
	bool bLocked = false;
	bool bCancelled = false;
	bool bLockFailed = false;
	{
		constexpr double BarScale = 180.0;
		FScopedSlowTask Task(static_cast<float>(BarScale), LOCTEXT("StartingConsoleRun", "Starting Asset Mover..."));
		Task.MakeDialog(true);
		const double Start = FPlatformTime::Seconds();
		double Shown = 0.0;
		for (;;)
		{
			if (HasMatchingPidMarker(LockAcquiredPath, ProcessId, Process))
			{
				bLocked = true;
				break;
			}
			if (FPaths::FileExists(LockFailedPath))
			{
				bLockFailed = true;
				break;
			}
			if (!FPlatformProcess::IsProcRunning(Process))
			{
				bLockFailed = FPaths::FileExists(LockFailedPath);
				break;
			}
			if (Task.ShouldCancel())
			{
				bCancelled = true;
				StopLaunchedProcess(JobDir, ProcessId, Process);
				break;
			}
			const double Elapsed = FPlatformTime::Seconds() - Start;
			const double Target = FMath::Min(Elapsed, BarScale - 1.0);
			if (Target > Shown)
			{
				Task.EnterProgressFrame(static_cast<float>(Target - Shown));
				Shown = Target;
			}
			else
			{
				Task.EnterProgressFrame(0.f);
			}
			FPlatformProcess::Sleep(0.1f);
		}
	}
	const bool bStillRunning = FPlatformProcess::IsProcRunning(Process);
	FPlatformProcess::CloseProc(Process);
	if (bLocked && bStillRunning)
	{
		OutLaunchedPid = ProcessId;
		return true;
	}
	if (bCancelled)
	{
		OutError = LOCTEXT("Cancelled", "Cancelled. Nothing was changed.");
		return false;
	}
	if (bLockFailed)
	{
		FString Reason;
		FFileHelper::LoadFileToString(Reason, *LockFailedPath);
		OutError = FText::FromString(Reason.IsEmpty()
			? FString(TEXT("Another Asset Mover operation is holding this project's lock. Wait for it to finish, then try again."))
			: Reason);
		return false;
	}
	OutError = LOCTEXT("ConsoleRunFailed", "The Asset Mover process exited before it could start. Check the log in Saved/AssetMover/Jobs.");
	return false;
}

void FAssetMoverEditor::HandleFilesLoaded()
{
	bInitialScanDone = true;
	CheckForNewFolders(0.f);
}

void FAssetMoverEditor::HandlePathAdded(const FString& Path)
{
	if (!bInitialScanDone || NewFolderTicker.IsValid())
	{
		return;
	}
	FString Mount, Relative;
	if (!AssetMover::SplitMount(Path, Mount, Relative) || Mount != TEXT("/Game/") || Relative.Contains(TEXT("/")))
	{
		return;
	}
	// Wait for the pack's files to finish arriving before offering it.
	NewFolderTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FAssetMoverEditor::CheckForNewFolders), 5.f);
}

bool FAssetMoverEditor::CheckForNewFolders(float DeltaTime)
{
	NewFolderTicker.Reset();
	const UAssetMoverSettings* Settings = GetDefault<UAssetMoverSettings>();
	if (!Settings->bWatchForNewTopLevelFolders)
	{
		return false;
	}

	UAssetMoverUserState* State = GetMutableDefault<UAssetMoverUserState>();
	const TArray<FString> Candidates = GetTopLevelCandidates();

	if (!State->bBaselineCaptured)
	{
		// First session with the plugin: record what is already here so only later arrivals are offered.
		State->KnownTopLevelFolders = Candidates;
		State->bBaselineCaptured = true;
		State->SaveConfig();
		return false;
	}

	for (const FString& Name : Candidates)
	{
		const bool bKnown = State->KnownTopLevelFolders.ContainsByPredicate([&Name](const FString& Folder) { return Folder.Equals(Name, ESearchCase::IgnoreCase); });
		if (!bKnown && !OfferedThisSession.Contains(Name))
		{
			OfferedThisSession.Add(Name);
			OfferMove(TEXT("/Game/") + Name);
		}
	}
	return false;
}

void FAssetMoverEditor::OfferMove(const FString& FolderPath)
{
	const FString DestinationRoot = GetDefault<UAssetMoverSettings>()->GetDestinationRoot();
	FNotificationInfo Info(FText::Format(LOCTEXT("NewFolder", "New content folder {0}. Move it under {1}?"),
		FText::FromString(FolderPath), FText::FromString(DestinationRoot)));
	Info.bFireAndForget = false;
	Info.ExpireDuration = 0.f;
	Info.bUseLargeFont = false;

	TSharedPtr<TWeakPtr<SNotificationItem>> ItemHolder = MakeShared<TWeakPtr<SNotificationItem>>();
	auto Dismiss = [ItemHolder]()
	{
		if (TSharedPtr<SNotificationItem> Item = ItemHolder->Pin())
		{
			Item->SetExpireDuration(0.f);
			Item->ExpireAndFadeout();
		}
	};

	Info.ButtonDetails.Add(FNotificationButtonInfo(
		LOCTEXT("MoveButton", "Move..."),
		LOCTEXT("MoveButtonTooltip", "Open Asset Mover with this folder, to check and start the move."),
		FSimpleDelegate::CreateLambda([FolderPath, Dismiss]()
		{
			Dismiss();
			FAssetMoverEditor::OpenTab(EAssetMoverPage::Move, FolderPath);
		}),
		SNotificationItem::CS_Pending));
	Info.ButtonDetails.Add(FNotificationButtonInfo(
		LOCTEXT("IgnoreButton", "Keep it here"),
		LOCTEXT("IgnoreButtonTooltip", "Leave this folder where it is and stop offering to move it."),
		FSimpleDelegate::CreateLambda([FolderPath, Dismiss]()
		{
			UAssetMoverUserState* State = GetMutableDefault<UAssetMoverUserState>();
			State->KnownTopLevelFolders.AddUnique(FPaths::GetCleanFilename(FolderPath));
			State->SaveConfig();
			Dismiss();
		}),
		SNotificationItem::CS_Pending));

	*ItemHolder = FSlateNotificationManager::Get().AddNotification(Info);
	if (TSharedPtr<SNotificationItem> Item = ItemHolder->Pin())
	{
		Item->SetCompletionState(SNotificationItem::CS_Pending);
	}
}

void FAssetMoverEditor::HandleAssetRemoved(const FAssetData& AssetData)
{
	if (!bInitialScanDone || !GetDefault<UAssetMoverSettings>()->bCleanUpAfterMapRemoval)
	{
		return;
	}
	if (AssetData.AssetClassPath != UWorld::StaticClass()->GetClassPathName())
	{
		return;
	}
	PendingRemovedMaps.AddUnique(AssetData.PackageName.ToString());
	if (!RemovedMapsTicker.IsValid())
	{
		// Let the delete or rename finish (and its packages unload) before looking at what it left behind.
		RemovedMapsTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FAssetMoverEditor::ProcessRemovedMaps), 3.f);
	}
}

bool FAssetMoverEditor::ProcessRemovedMaps(float DeltaTime)
{
	RemovedMapsTicker.Reset();
	TArray<FString> Maps = MoveTemp(PendingRemovedMaps);
	PendingRemovedMaps.Reset();

	TArray<FString> RemovedDirectories;
	TArray<FString> MapNames;
	for (const FString& MapName : Maps)
	{
		if (FPackageName::DoesPackageExist(MapName) || FindPackage(nullptr, *MapName))
		{
			continue;
		}
		const TArray<FString> MapDirectories = AssetMover::GetExternalDirectoriesForMap(MapName);
		bool bAnyLoaded = false;
		for (const FString& LongPath : ULevel::GetExternalActorsPaths(MapName))
		{
			bAnyLoaded |= AssetMover::IsAnyPackageLoadedUnder(LongPath);
		}
		for (const FString& LongPath : ULevel::GetExternalObjectsPaths(MapName))
		{
			bAnyLoaded |= AssetMover::IsAnyPackageLoadedUnder(LongPath);
		}
		if (MapDirectories.IsEmpty() || bAnyLoaded)
		{
			continue;
		}
		RemovedDirectories.Append(MapDirectories);
		MapNames.Add(FPackageName::GetShortName(MapName));
	}

	// A removed map's actor folder can also hold the folders of maps saved in a folder of the same name
	// (/Game/Maps/Town.umap and /Game/Maps/Town/Interior.umap), so only folders the orphan scan finds ownerless move.
	TArray<FString> Directories;
	if (!RemovedDirectories.IsEmpty())
	{
		for (const AssetMover::FOrphanGroup& Group : AssetMover::FindOrphanedExternalFiles(true))
		{
			for (const FString& Removed : RemovedDirectories)
			{
				if (FPaths::IsSamePath(Group.Directory, Removed) || FPaths::IsUnderDirectory(Group.Directory, Removed))
				{
					Directories.AddUnique(Group.Directory);
					break;
				}
			}
		}
	}
	if (Directories.IsEmpty())
	{
		return false;
	}

	int32 Files = 0;
	for (const FString& Directory : Directories)
	{
		Files += AssetMover::GetDirStats(Directory).Files;
	}
	FString QuarantineDir;
	FString Error;
	const bool bOk = AssetMover::QuarantineDirectories(Directories,
		FString::Printf(TEXT("Left behind after %s was deleted or moved"), *FString::Join(MapNames, TEXT(", "))), QuarantineDir, Error);
	UE_LOG(LogAssetMover, Display, TEXT("Quarantined %d actor/object files left behind by %s in %s."), Files, *FString::Join(MapNames, TEXT(", ")), *QuarantineDir);
	Notify(bOk
		? FText::Format(LOCTEXT("MapLeftovers", "{0} left {1} actor files behind. Moved them to {2}."), FText::FromString(FString::Join(MapNames, TEXT(", "))), FText::AsNumber(Files), FText::FromString(QuarantineDir))
		: FText::Format(LOCTEXT("MapLeftoversFailed", "Could not move leftover actor files: {0}"), FText::FromString(Error)),
		bOk ? SNotificationItem::CS_Success : SNotificationItem::CS_Fail, 10.f);
	return false;
}

void FAssetMoverEditor::ShowFinishedJobs()
{
	TArray<FString> JobDirectories;
	IFileManager::Get().FindFiles(JobDirectories, *(AssetMover::GetJobsDirectory() / TEXT("*")), false, true);
	JobDirectories.Sort();

	int32 Shown = 0;
	for (int32 Index = JobDirectories.Num() - 1; Index >= 0 && Shown < 3; --Index)
	{
		const FString JobDir = AssetMover::GetJobDirectory(JobDirectories[Index]);
		const FString ReportPath = JobDir / TEXT("report.json");
		FAssetMoverReport Report;
		if (!AssetMover::LoadJson(Report, ReportPath))
		{
			continue;
		}
		if (!Report.UnshownRollbackRefusal.IsEmpty())
		{
			// A command-line rollback refused before it changed anything; the report itself is the move's again.
			const FString Reason = Report.UnshownRollbackRefusal;
			Report.UnshownRollbackRefusal.Reset();
			AssetMover::SaveJson(Report, ReportPath);
			++Shown;
			FNotificationInfo Info(FText::Format(LOCTEXT("RollbackRefused", "Restoring {0} from the backup was refused. Nothing was changed."),
				FText::FromString(AssetMover::Text::ShortName(Report.Job.Source))));
			Info.SubText = FText::FromString(Reason);
			Info.bFireAndForget = true;
			Info.ExpireDuration = 30.f;
			Info.bUseLargeFont = false;
			const FString JobId = JobDirectories[Index];
			Info.Hyperlink = FSimpleDelegate::CreateLambda([JobId]() { FAssetMoverEditor::OpenTab(EAssetMoverPage::History, JobId); });
			Info.HyperlinkText = LOCTEXT("ShowRefusalDetails", "Show details");
			if (TSharedPtr<SNotificationItem> Item = FSlateNotificationManager::Get().AddNotification(Info))
			{
				Item->SetCompletionState(SNotificationItem::CS_Fail);
			}
			continue;
		}
		if (Report.bReported || !AssetMover::Text::IsFinishedStatus(Report.Status))
		{
			continue;
		}
		Report.bReported = true;
		AssetMover::SaveJson(Report, ReportPath);
		++Shown;

		const bool bGood = Report.Status == TEXT("succeeded") || Report.Status == TEXT("rolled_back") || Report.Status == TEXT("dry_run");
		const bool bWarnings = Report.Status == TEXT("succeeded_with_warnings");
		FNotificationInfo Info(FText::FromString(AssetMover::Text::GetHeadline(Report)));
		Info.SubText = FText::FromString(AssetMover::Text::GetProjectState(Report));
		Info.bFireAndForget = true;
		Info.ExpireDuration = bGood ? 12.f : 30.f;
		Info.bUseLargeFont = false;
		const FString JobId = JobDirectories[Index];
		Info.Hyperlink = FSimpleDelegate::CreateLambda([JobId]() { FAssetMoverEditor::OpenTab(EAssetMoverPage::History, JobId); });
		Info.HyperlinkText = LOCTEXT("ShowDetails", "Show details");
		if (TSharedPtr<SNotificationItem> Item = FSlateNotificationManager::Get().AddNotification(Info))
		{
			Item->SetCompletionState(bGood ? SNotificationItem::CS_Success : bWarnings ? SNotificationItem::CS_None : SNotificationItem::CS_Fail);
		}
		if (!bGood && !bWarnings && Shown == 1)
		{
			// A move that didn't finish leaves the project in between; show what happened and what to do next.
			OpenTab(EAssetMoverPage::History, JobId);
		}
	}
}

#undef LOCTEXT_NAMESPACE
