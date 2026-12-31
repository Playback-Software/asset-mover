#include "AssetMoverPipeline.h"

#include "AssetMoverBaseline.h"
#include "AssetMoverCore.h"
#include "AssetMoverDiskSpace.h"
#include "AssetMoverLog.h"
#include "AssetMoverPortability.h"
#include "AssetMoverRetry.h"
#include "AssetMoverSettings.h"
#include "AssetMoverText.h"
#include "AssetMoverUpdateReview.h"
#include "AssetMoverWriteAccess.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeLock.h"

using namespace AssetMover;

namespace
{
	/** At most this many findings become separate problems or warnings; the rest are counted. */
	constexpr int32 MaxReportedFindings = 20;

	/** Paths of Files relative to Root, forward slashes, without OS metadata files. */
	TArray<FString> RelativeFiles(const FString& Root, const TArray<FString>* Files)
	{
		TArray<FString> Out;
		if (!Files)
		{
			return Out;
		}
		FString Base = Root;
		FPaths::NormalizeDirectoryName(Base);
		for (FString File : *Files)
		{
			FPaths::NormalizeFilename(File);
			if (File.StartsWith(Base + TEXT("/")) && !IsOsMetadataFilename(File))
			{
				Out.Add(File.Mid(Base.Len() + 1));
			}
		}
		return Out;
	}

	void AddCapped(TArray<FString>& Target, const TArray<FString>& Lines, TFunctionRef<FString(const FString&)> Decorate)
	{
		for (int32 Index = 0; Index < Lines.Num() && Index < MaxReportedFindings; ++Index)
		{
			Target.AddUnique(Decorate(Lines[Index]));
		}
		if (Lines.Num() > MaxReportedFindings)
		{
			Target.AddUnique(FString::Printf(TEXT("... and %d more (see report.json)."), Lines.Num() - MaxReportedFindings));
		}
	}
}

void FAssetMoverPipeline::CheckPortability(const TMap<FString, TArray<FString>>& Listed, TArray<FString>& Problems)
{
	Portability::FInputs Inputs;
	Inputs.DestinationContentPath = Job.Destination;
	Inputs.JobDir = JobDir;
	Inputs.bReplace = Job.bReplaceExisting;
	if (Job.bBackup)
	{
		Inputs.BackupRoot = !Report.BackupDir.IsEmpty() ? Report.BackupDir : (GetDefault<UAssetMoverSettings>()->GetBackupDirectory() / Job.JobId);
	}
	struct FGroup
	{
		const TCHAR* Label;
		const FString& SourceFolder;
		const FString& DestinationFolder;
		const TCHAR* BackupSubdir;
	};
	const FGroup Groups[] =
	{
		{ TEXT("content"), SourceDir, DestinationDir, TEXT("Source") },
		{ TEXT("actor files"), SourceActorsDir, DestinationActorsDir, TEXT("ExternalActors") },
		{ TEXT("object files"), SourceObjectsDir, DestinationObjectsDir, TEXT("ExternalObjects") },
	};
	for (const FGroup& Group : Groups)
	{
		Portability::FPathGroup& Entry = Inputs.Groups.AddDefaulted_GetRef();
		Entry.Label = Group.Label;
		Entry.DestinationRoot = Group.DestinationFolder;
		FPaths::NormalizeDirectoryName(Entry.DestinationRoot);
		Entry.BackupSubdir = Group.BackupSubdir;
		Entry.RelativePaths = RelativeFiles(Group.SourceFolder, Listed.Find(Group.SourceFolder));
	}

	// The budget stands for Windows' path limit. A check against Linux rules alone only applies it when the user made it strict,
	// so that a long but valid path does not put every move into "succeeded with warnings".
	const bool bUseBudget = Options.bStrictPathLength || Portability::ResolveRules(Options.Portability).bWindows;
	const Portability::FBudget Budget{ bUseBudget ? FMath::Max(1, Options.PathLengthBudget) : MAX_int32, Options.bStrictPathLength };
	const Portability::FResult Result = Portability::Analyze(Inputs, Options.Portability, Budget);
	Report.PortabilityTarget = Portability::ToString(Options.Portability);
	Report.PortabilityFindings = Result.Describe(false);

	const FString Target = Portability::ToString(Options.Portability);
	int32 Blocking = 0;
	for (const Portability::FFinding& Finding : Result.Findings)
	{
		const FString Line = Finding.Path.IsEmpty() ? Finding.Message : FString::Printf(TEXT("%s: %s"), *Finding.Path, *Finding.Message);
		if (Finding.bBlocking)
		{
			if (++Blocking <= MaxReportedFindings)
			{
				Problems.Add(FString::Printf(TEXT("Not portable (%s): %s Asset Mover never renames assets; rename it in the pack first."), *Target, *Line));
			}
		}
		else
		{
			Report.Warnings.AddUnique(FString::Printf(TEXT("Path length (%s): %s"), *Target, *Line));
		}
	}
	if (Blocking > MaxReportedFindings)
	{
		Problems.Add(FString::Printf(TEXT("... and %d more portability problems (see report.json)."), Blocking - MaxReportedFindings));
	}
}

void FAssetMoverPipeline::CheckWriteAccess(const TMap<FString, TArray<FString>>& Listed, bool bEditsConfig, TArray<FString>& Problems)
{
	const bool bSourceControl = Options.SourceControl != EAssetMoverSourceControlMode::Off;
	if (!Options.bCheckWriteAccess && !bSourceControl)
	{
		return;
	}
	const bool bMoved = IsStageDone(TEXT("Move"));
	TArray<TPair<FString, FString>> Pairs;
	TArray<FString> Replaced;
	TArray<FString> Config;
	TArray<WriteAccess::FPlannedChange> Changes;

	auto Absolute = [](const FString& Root, const FString& Relative)
	{
		FString Base = Root;
		FPaths::NormalizeDirectoryName(Base);
		return Base / Relative;
	};
	if (!bMoved)
	{
		const TPair<const FString*, const FString*> Folders[] = { { &SourceDir, &DestinationDir }, { &SourceActorsDir, &DestinationActorsDir }, { &SourceObjectsDir, &DestinationObjectsDir } };
		for (const TPair<const FString*, const FString*>& Folder : Folders)
		{
			for (const FString& Relative : RelativeFiles(*Folder.Key, Listed.Find(*Folder.Key)))
			{
				Pairs.Emplace(Absolute(*Folder.Key, Relative), Absolute(*Folder.Value, Relative));
			}
		}
		if (Job.bReplaceExisting && !IsStageDone(TEXT("ClearDestination")))
		{
			for (const FString* Folder : { &DestinationDir, &DestinationActorsDir, &DestinationObjectsDir })
			{
				for (const FString& Relative : RelativeFiles(*Folder, Listed.Find(*Folder)))
				{
					Replaced.Add(Absolute(*Folder, Relative));
				}
			}
		}
		if (bEditsConfig)
		{
			Config.Add(GetDefaultEngineIniPath());
		}
		Changes = WriteAccess::BuildChangeSet(Pairs, Replaced, Config);
	}
	else
	{
		// The pack is already in place: what is left to write is each package's resave.
		for (const FString* Folder : { &DestinationDir, &DestinationActorsDir })
		{
			for (const FString& Relative : RelativeFiles(*Folder, Listed.Find(*Folder)))
			{
				if (FPackageName::IsPackageFilename(Relative))
				{
					Changes.Add({ Absolute(*Folder, Relative), WriteAccess::EChange::Resave });
				}
			}
		}
	}

	TArray<WriteAccess::FFinding> Findings;
	bool bProviderAvailable = false;
	FString ProviderName;
	WriteAccess::Inspect(Changes, Options.SourceControl, Findings, bProviderAvailable, ProviderName);
	const WriteAccess::FGroups Groups = WriteAccess::Group(Findings);
	const WriteAccess::FDecision Decision = WriteAccess::Decide(Groups, Options.SourceControl, Options.bCheckWriteAccess, bProviderAvailable);

	Report.WriteAccess = WriteAccess::Summarize(Groups, Options.SourceControl, ProviderName);
	Report.WriteAccess.Notes.Add(FString::Printf(TEXT("%d planned changes were checked."), Changes.Num()));
	if (Job.bDryRun)
	{
		Report.WriteAccess.Notes.Add(TEXT("Dry run: no write probes were made; only file attributes and source control state were read."));
	}
	else if (Options.bCheckWriteAccess && !bMoved)
	{
		// The one probe: a real run creates and deletes a tiny file where the pack will land.
		FString WriteError;
		if (!CanWriteFile(DestinationDir, WriteError))
		{
			Problems.Add(WriteError);
		}
	}
	AddCapped(Problems, Decision.Blockers, [](const FString& Line) { return Line; });
	AddCapped(Report.Warnings, Decision.Warnings, [](const FString& Line) { return Line; });
}

void FAssetMoverPipeline::CheckLocalChanges(TArray<FString>& Problems)
{
	if (Options.LocalChanges == EAssetMoverLocalChangesPolicy::Allow)
	{
		Report.Preview.LocalChangesState.Reset();
		return;
	}
	FString Error;
	bool bOk = false;
	FAssetMoverPreview Local;
	RunBlocking([&]()
	{
		bOk = BuildLocalChanges(Job.Destination, Local, Error);
		return true;
	});
	if (!bOk)
	{
		Problems.Add(FString::Printf(TEXT("Could not compare %s with its recorded baseline: %s"), *Job.Destination, *Error));
		return;
	}
	Report.Preview.LocalChangesState = Local.LocalChangesState;
	Report.Preview.LocalChangesNote = Local.LocalChangesNote;
	Report.Preview.LocallyModified = Local.LocallyModified;
	Report.Preview.LocallyAdded = Local.LocallyAdded;
	Report.Preview.LocallyDeleted = Local.LocallyDeleted;

	FString Message;
	switch (Baseline::Decide(Local, Options.LocalChanges, Message))
	{
	case Baseline::EVerdict::Block:
		Problems.Add(Message);
		break;
	case Baseline::EVerdict::Warn:
		Report.Warnings.AddUnique(Message);
		break;
	case Baseline::EVerdict::Clear:
	default:
		break;
	}
}

void FAssetMoverPipeline::ForecastDiskSpace(const TMap<FString, TArray<FString>>& Listed, TArray<FString>& Problems)
{
	DiskSpace::FMoveSizes Sizes;
	Sizes.SourceDir = SourceDir;
	Sizes.DestinationDir = DestinationDir;
	Sizes.BackupDir = !Report.BackupDir.IsEmpty() ? Report.BackupDir : GetDefault<UAssetMoverSettings>()->GetBackupDirectory();
	Sizes.JobDir = JobDir;
	Sizes.bBackup = Job.bBackup;
	Sizes.bReplace = Job.bReplaceExisting;
	Sizes.bBackupDone = IsStageDone(TEXT("Backup"));
	Sizes.bClearDone = IsStageDone(TEXT("ClearDestination"));
	Sizes.bMoveDone = IsStageDone(TEXT("Move"));
	Sizes.bResaveDone = IsStageDone(TEXT("ResaveMaps"));

	// Sizes come from whichever side holds the pack now: the source before the move, the destination after it.
	const bool bAtSource = !Sizes.bMoveDone && IFileManager::Get().DirectoryExists(*SourceDir);
	const FString* Folders[3] = { bAtSource ? &SourceDir : &DestinationDir, bAtSource ? &SourceActorsDir : &DestinationActorsDir, bAtSource ? &SourceObjectsDir : &DestinationObjectsDir };
	TArray<DiskSpace::FFileSize> Sized[3];
	for (int32 Group = 0; Group < 3; ++Group)
	{
		for (const FString& Relative : RelativeFiles(*Folders[Group], Listed.Find(*Folders[Group])))
		{
			DiskSpace::FFileSize& Entry = Sized[Group].AddDefaulted_GetRef();
			Entry.RelativePath = Relative;
			Entry.Size = FMath::Max<int64>(0, IFileManager::Get().FileSize(*(*Folders[Group] / Relative)));
			Sizes.SourceBytes += Entry.Size;
		}
	}
	DiskSpace::FindLargest(Sized[0], Sized[1], Sized[2], Sizes.LargestPackageBytes, Sizes.LargestMapBytes);
	if (Job.bReplaceExisting && !Sizes.bClearDone && !Sizes.bMoveDone)
	{
		Sizes.ReplacedBytes = GetDirStats(DestinationDir).Bytes + GetDirStats(DestinationActorsDir).Bytes + GetDirStats(DestinationObjectsDir).Bytes;
	}

	// Do not let the extra reserve margin strand an in-progress Resume (for example between Move and Redirect) or a Retry.
	const FAssetMoverStage* MoveStage = Report.Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("Move"); });
	const bool bMoveMayHaveStarted = MoveStage && !Sizes.bMoveDone && !StageNeverStarted(*MoveStage);
	const bool bResumingOrRetrying = Sizes.bBackupDone || Sizes.bClearDone || Sizes.bMoveDone || bMoveMayHaveStarted
		|| HasClearedDestination(JobDir, Report) || Options.bRetry || Options.bRetryActors;
	const int64 ConfiguredReserve = DiskSpace::ReserveBytesFromGigabytes(Options.MinimumFreeSpaceGB);
	const int64 Reserve = bResumingOrRetrying ? 0 : ConfiguredReserve;
	Report.SpaceForecast = DiskSpace::Forecast(DiskSpace::BuildMovePhases(Sizes), Reserve);
	for (const FAssetMoverSpaceForecast& Forecast : Report.SpaceForecast)
	{
		if (!Forecast.bSufficient)
		{
			Problems.Add(TEXT("Not enough free disk space. ") + DiskSpace::Describe(Forecast)
				+ TEXT(" Adjust MinimumFreeSpaceGB in Project Settings or pass -MinFreeSpaceGB=N, or free up space; Asset Mover never deletes backups, quarantines or snapshots to make room."));
		}
		else if (bResumingOrRetrying && ConfiguredReserve > 0 && Forecast.FreeBytes >= 0 && Forecast.FreeBytes < Forecast.PeakBytes + ConfiguredReserve)
		{
			Report.Warnings.AddUnique(FString::Printf(TEXT("%s is below the %d GB free-space reserve (continuing because this job is resuming or retrying). Adjust MinimumFreeSpaceGB in Project Settings or pass -MinFreeSpaceGB=N."),
				*Forecast.Path, Options.MinimumFreeSpaceGB));
		}
		else if (!Forecast.Note.IsEmpty())
		{
			Report.Warnings.AddUnique(FString::Printf(TEXT("%s: %s"), *Forecast.Path, *Forecast.Note));
		}
	}
}

bool FAssetMoverPipeline::CaptureActorInventories(FString& OutDetail)
{
	IFileManager::Get().MakeDirectory(*(JobDir / TEXT("actor-identity")), true);
	TArray<FString> Maps;
	for (const FAssetMoverPackage& Package : Inventory.Packages)
	{
		if (Package.bIsMap)
		{
			Maps.Add(Package.PackageName);
		}
	}
	Maps.Sort();
	for (int32 Index = 0; Index < Maps.Num(); ++Index)
	{
		const FString DestinationMap = RemapPackageName(Maps[Index], Job.Source, Job.Destination);
		const FString Path = ActorIdentity::GetInventoryPath(JobDir, DestinationMap, TEXT("before"));
		FAssetMoverMapActorInventory Existing;
		if (FPaths::FileExists(Path) && LoadJson(Existing, Path))
		{
			continue;
		}
		SetProgress(Index, Maps.Num(), Maps[Index], FString::Printf(TEXT("Taking an inventory of the actors in %s"), *FPackageName::GetShortName(Maps[Index])));
		WorkerMessage = TEXT("Reading actors before the move");

		const int32 ErrorsBefore = Report.Errors.Num();
		FAssetMoverWorkerReport WorkerReport;
		const bool bOk = RunWorker(FString::Printf(TEXT("identity-before-%02d-%s"), Index + 1, *FPackageName::GetShortName(Maps[Index])), TEXT("actors"), { Maps[Index] }, WorkerReport,
			// An earlier move of this folder left redirects to the destination. With them, the source map would load as the
			// copy being replaced, and the inventory would describe the old version instead of the incoming one.
			FString::Printf(TEXT(" -SetAsideRedirectsFrom=%s -SetAsideRedirectsTo=%s"), *Job.Source, *Job.Destination));
		FAssetMoverMapActorInventory Result;
		if (bOk && WorkerReport.Items.Num() == 1 && WorkerReport.Items[0].Result == TEXT("loaded"))
		{
			Result = WorkerReport.Items[0].ActorInventory;
		}
		else
		{
			// The inventory is optional evidence: a map that cannot be read before the move is reported as an incomplete baseline,
			// not as a failed move, and the worker's own errors do not become job errors.
			Result.bApplicable = true;
			Result.bComplete = false;
			if (bOk && WorkerReport.Items.Num() == 1)
			{
				Result.Notes.Add(FString::Printf(TEXT("The map did not load cleanly before the move (%s)."), *WorkerReport.Items[0].Result));
				Result.Notes.Append(WorkerReport.Items[0].Messages);
			}
			else
			{
				for (int32 ErrorIndex = ErrorsBefore; ErrorIndex < Report.Errors.Num(); ++ErrorIndex)
				{
					Result.Notes.Add(Report.Errors[ErrorIndex]);
				}
				Result.Notes.Add(TEXT("The inventory worker did not finish."));
			}
			if (Report.Errors.Num() > ErrorsBefore)
			{
				Report.Errors.SetNum(ErrorsBefore);
			}
			Report.Warnings.AddUnique(FString::Printf(TEXT("The actors of %s could not all be read before the move, so their identity check will be incomplete."), *Maps[Index]));
		}
		Result.MapPackage = DestinationMap;
		if (bChildStillRunning.Load())
		{
			OutDetail = FString::Printf(TEXT("The inventory worker for %s did not stop. Nothing was changed."), *Maps[Index]);
			return false;
		}
		if (!SaveJson(Result, Path))
		{
			OutDetail = FString::Printf(TEXT("Could not write %s."), *Path);
			return false;
		}
	}
	return true;
}

void FAssetMoverPipeline::VerifyActorIdentity()
{
	Report.ActorIdentityResults.Reset();
	TArray<FString> Maps = GetOrderedPackages(true, false);
	Maps.RemoveAll([this](const FString& Name) { return Report.VerifyCrashedPackages.Contains(Name); });
	for (int32 Index = 0; Index < Maps.Num(); ++Index)
	{
		const FString& Map = Maps[Index];
		const FString BeforePath = ActorIdentity::GetInventoryPath(JobDir, Map, TEXT("before"));
		FAssetMoverMapActorInventory Before;
		if (!FPaths::FileExists(BeforePath) || !LoadJson(Before, BeforePath))
		{
			FAssetMoverActorIdentityResult& Missing = Report.ActorIdentityResults.AddDefaulted_GetRef();
			Missing.MapPackage = Map;
			Missing.bBaselineComplete = false;
			Missing.Note = TEXT("No inventory of this map's actors was taken before the move (the job started without -VerifyActorIdentity, or the inventory file is gone), so its actors cannot be compared.");
			for (const FString& Line : ActorIdentity::Describe(Missing))
			{
				Report.VerifyProblems.AddUnique(Line);
			}
			continue;
		}
		if (!Before.bApplicable)
		{
			ReleaseKeptSnapshot(Map);
			continue;
		}
		SetProgress(Index, Maps.Num(), Map, FString::Printf(TEXT("Comparing the actors of %s with their inventory before the move"), *FPackageName::GetShortName(Map)));
		WorkerMessage = TEXT("Reading actors after the move");

		const int32 ErrorsBefore = Report.Errors.Num();
		FAssetMoverWorkerReport WorkerReport;
		const bool bOk = RunWorker(FString::Printf(TEXT("identity-after-%02d-%s"), Index + 1, *FPackageName::GetShortName(Map)), TEXT("actors"), { Map }, WorkerReport);
		FAssetMoverMapActorInventory After;
		After.MapPackage = Map;
		After.bApplicable = true;
		if (bOk && WorkerReport.Items.Num() == 1 && WorkerReport.Items[0].Result == TEXT("loaded"))
		{
			After = WorkerReport.Items[0].ActorInventory;
			After.MapPackage = Map;
		}
		else
		{
			After.bComplete = false;
			if (bOk && WorkerReport.Items.Num() == 1)
			{
				After.Notes.Append(WorkerReport.Items[0].Messages);
			}
			if (Report.Errors.Num() > ErrorsBefore)
			{
				After.Notes.Add(Report.Errors.Last());
				Report.Errors.SetNum(ErrorsBefore);
			}
		}
		SaveJson(After, ActorIdentity::GetInventoryPath(JobDir, Map, TEXT("after")));

		FAssetMoverActorIdentityResult Result = ActorIdentity::Diff(Before, After, Map);
		if (!After.bComplete)
		{
			Result.Note += (Result.Note.IsEmpty() ? FString() : FString(TEXT(" "))) + TEXT("The actors could not all be read after the move, so the comparison is incomplete.");
			Result.bBaselineComplete = false;
		}
		const bool bProblems = ActorIdentity::HasProblems(Result) || !After.bComplete;
		for (const FString& Line : ActorIdentity::Describe(Result))
		{
			Report.VerifyProblems.AddUnique(Line);
		}
		if (!After.bComplete && !ActorIdentity::HasProblems(Result))
		{
			Report.VerifyProblems.AddUnique(FString::Printf(TEXT("%s: %s"), *FPackageName::GetShortName(Map), *Result.Note));
		}
		Report.ActorIdentityResults.Add(MoveTemp(Result));
		if (!bProblems)
		{
			ReleaseKeptSnapshot(Map);
		}
		else
		{
			Report.Warnings.AddUnique(FString::Printf(TEXT("The snapshot of %s taken before its resave was kept, because its actor identity check found something to look at: %s"),
				*FPackageName::GetShortName(Map), *GetMapSnapshotDir(Map)));
		}
	}
}

void FAssetMoverPipeline::ReleaseKeptSnapshot(const FString& DestinationMap)
{
	const FString SnapshotDir = GetMapSnapshotDir(DestinationMap);
	// Only a committed snapshot (its resave was accepted) can be cleaned up; one that is still restorable is never touched here.
	if (!IFileManager::Get().DirectoryExists(*SnapshotDir) || FPaths::FileExists(SnapshotDir / TEXT("complete.txt")) || !FPaths::FileExists(SnapshotDir / TEXT("committed.txt"))
		|| HasLinkedPathComponent(SnapshotDir, JobDir / TEXT("snapshots")))
	{
		return;
	}
	FString Error;
	if (!RemoveMapSnapshot(SnapshotDir, JobDir / TEXT("snapshots"), Error))
	{
		UE_LOG(LogAssetMover, Warning, TEXT("%s"), *Error);
	}
}

void FAssetMoverPipeline::RecordBaseline()
{
	if (Options.bRollback || Options.bPreview || Job.bDryRun || !IFileManager::Get().DirectoryExists(*DestinationDir))
	{
		return;
	}
	int32 Files = 0;
	FString Error;
	const FString Canonical = CanonicalProjectPath(DestinationDir);
	const bool bOk = RunBlocking([&]()
	{
		return Baseline::Capture(Job, Canonical, Baseline::MakeFolders(DestinationDir, DestinationActorsDir, DestinationObjectsDir), JobDir, Files, Error);
	});
	if (bOk)
	{
		Report.BaselineFiles = Files;
	}
	else
	{
		Report.Warnings.AddUnique(FString::Printf(TEXT("The destination baseline could not be recorded, so a later update cannot tell which files were changed by hand: %s"), *Error));
	}
}

void FAssetMoverPipeline::RestoreBaselineAfterRollback()
{
	FString Error;
	if (!Baseline::RestoreAfterRollback(Job.JobId, CanonicalProjectPath(DestinationDir), JobDir, Error))
	{
		Report.Warnings.AddUnique(FString::Printf(TEXT("The destination baseline could not be put back: %s"), *Error));
	}
}
