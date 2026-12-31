#include "AssetMoverPipeline.h"

#include "AssetMoverCore.h"
#include "AssetMoverDiskSpace.h"
#include "AssetMoverLog.h"
#include "AssetMoverSettings.h"
#include "AssetMoverText.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"

using namespace AssetMover;

namespace
{
	constexpr int32 MaxPreviewListed = 200;

	FString RenderPreview(const FAssetMoverRollbackPreview& Preview)
	{
		FString Body = FString::Printf(TEXT("# Rollback preview for %s\n\n"), *Preview.JobId);
		Body += Preview.bWouldProceed ? TEXT("**A rollback would proceed.**\n\n") : FString::Printf(TEXT("**A rollback would be refused:** %s\n\n"), *Preview.Blocker);
		Body += FString::Printf(TEXT("Move: `%s` -> `%s`. Nothing was changed by this preview.\n\n"), *Preview.Source, *Preview.Destination);
		Body += FString::Printf(TEXT("- Backup integrity: %s\n- Backup ownership: %s\n"), *Preview.BackupIntegrity, *Preview.BackupOwnership);
		if (!Preview.NewerOverlappingJobs.IsEmpty())
		{
			Body += FString::Printf(TEXT("- Newer jobs on these folders (roll them back first): %s\n"), *FString::Join(Preview.NewerOverlappingJobs, TEXT(", ")));
		}
		Body += TEXT("\n## Folders\n\n");
		for (const FAssetMoverRollbackFolder& Folder : Preview.Folders)
		{
			Body += FString::Printf(TEXT("- `%s`: %d live files (%s) are parked; %d files (%s) come back from `%s`\n"), *Folder.Live, Folder.LiveFiles,
				*Text::FormatBytes(Folder.LiveBytes), Folder.RestoreFiles, *Text::FormatBytes(Folder.RestoreBytes), *Folder.BackupSubdir);
		}
		if (!Preview.RedirectsRemoved.IsEmpty() || !Preview.RedirectsRetained.IsEmpty())
		{
			Body += TEXT("\n## Redirects\n\n");
			for (const FString& Line : Preview.RedirectsRemoved)
			{
				Body += FString::Printf(TEXT("- removed: `%s`\n"), *Line);
			}
			for (const FString& Line : Preview.RedirectsRetained)
			{
				Body += FString::Printf(TEXT("- kept: `%s`\n"), *Line);
			}
		}
		if (!Preview.PackagesDisappearing.IsEmpty())
		{
			Body += FString::Printf(TEXT("\n## Packages that will no longer exist (%d)\n\n"), Preview.PackagesDisappearing.Num());
			for (int32 Index = 0; Index < FMath::Min(Preview.PackagesDisappearing.Num(), 30); ++Index)
			{
				Body += FString::Printf(TEXT("- %s\n"), *Preview.PackagesDisappearing[Index]);
			}
		}
		if (!Preview.ExternalReferencers.IsEmpty())
		{
			Body += FString::Printf(TEXT("\n## Project assets that reference them (%d)\n\n"), Preview.ExternalReferencers.Num());
			for (const FString& Line : Preview.ExternalReferencers)
			{
				Body += FString::Printf(TEXT("- %s\n"), *Line);
			}
		}
		if (!Preview.SpaceForecast.IsEmpty())
		{
			Body += TEXT("\n## Disk space\n\n");
			for (const FAssetMoverSpaceForecast& Forecast : Preview.SpaceForecast)
			{
				Body += FString::Printf(TEXT("- %s%s\n"), *DiskSpace::Describe(Forecast), Forecast.bSufficient ? TEXT("") : TEXT(" **Not enough.**"));
			}
		}
		for (const FString& Note : Preview.Notes)
		{
			Body += FString::Printf(TEXT("\n> %s\n"), *Note);
		}
		return Body;
	}
}

namespace AssetMover
{
	bool IsPreviewOutputSeparate(const FString& OutputDir, const FString& JobsDirectory)
	{
		FString Output = FPaths::ConvertRelativePathToFull(OutputDir);
		FString Jobs = FPaths::ConvertRelativePathToFull(JobsDirectory);
		FPaths::NormalizeDirectoryName(Output);
		FPaths::NormalizeDirectoryName(Jobs);
		return !FPaths::IsSamePath(Output, Jobs) && !FPaths::IsUnderDirectory(Output, Jobs);
	}
}

bool FAssetMoverPipeline::PreviewRollback(FAssetMoverRollbackPreview& OutPreview, FString& OutError)
{
	OutPreview = FAssetMoverRollbackPreview();
	if (!IsValidJobId(Job.JobId))
	{
		OutError = FString::Printf(TEXT("Invalid job ID '%s'."), *Job.JobId);
		return false;
	}
	JobDir = GetJobDirectory(Job.JobId);
	FAssetMoverReport Loaded;
	if (!LoadJson(Loaded, JobDir / TEXT("report.json")) || Loaded.Job.JobId != Job.JobId)
	{
		OutError = FString::Printf(TEXT("There is no readable report for job %s in %s."), *Job.JobId, *JobDir);
		return false;
	}
	Report = Loaded;
	Job = Report.Job;
	Job.Source = NormalizeContentPath(Job.Source);
	Job.Destination = NormalizeContentPath(Job.Destination);
	bInventoryLoaded = LoadJson(Inventory, JobDir / TEXT("inventory.json"));
	if (!PreparePaths(OutError))
	{
		return false;
	}

	OutPreview.JobId = Job.JobId;
	OutPreview.Source = Job.Source;
	OutPreview.Destination = Job.Destination;
	OutPreview.GeneratedUtc = UtcNow();

	if (Report.Status == TEXT("rolled_back"))
	{
		OutPreview.Notes.Add(TEXT("This job was already rolled back."));
	}
	if (IsAnyEditorRunning(nullptr, Options.bIgnoreRunningEditors))
	{
		OutPreview.Notes.Add(TEXT("An Unreal Editor or commandlet is running on this project. A real rollback refuses to start until it is closed; this preview does not need that."));
	}
	if (FPaths::FileExists(JobDir / TEXT("rollback/started.txt")))
	{
		OutPreview.Notes.Add(TEXT("A rollback of this job already started and did not finish. Running it again continues it; the live files below may already be partly parked."));
	}

	// The rollback's own checks, with no write probe and no marker.
	FString Detail;
	bool bNeedsIniWrite = false;
	ERollbackCheck FailedCheck = ERollbackCheck::Passed;
	const bool bValid = ValidateRollbackPreconditions(Detail, bNeedsIniWrite, /*bProbeWrites=*/false, &FailedCheck);
	OutPreview.bWouldProceed = bValid && Report.Status != TEXT("rolled_back");
	if (!bValid)
	{
		OutPreview.Blocker = Detail;
	}
	else if (Report.Status == TEXT("rolled_back"))
	{
		OutPreview.Blocker = TEXT("This job was already rolled back.");
	}
	switch (FailedCheck)
	{
	case ERollbackCheck::Passed:
		OutPreview.BackupIntegrity = TEXT("verified: the backup's files match its manifest, or its recorded counts for a 0.1.0 backup");
		OutPreview.BackupOwnership = TEXT("verified: the backup folder belongs to this job and project");
		break;
	case ERollbackCheck::Environment:
	case ERollbackCheck::Backup:
		OutPreview.BackupIntegrity = TEXT("not verified: ") + Detail;
		OutPreview.BackupOwnership = TEXT("not reached");
		break;
	case ERollbackCheck::Ownership:
		OutPreview.BackupIntegrity = TEXT("not reached");
		OutPreview.BackupOwnership = TEXT("refused: ") + Detail;
		break;
	default:
		// The backup checks run before the newer-job and configuration checks, so they passed.
		OutPreview.BackupIntegrity = TEXT("verified: the backup's files match its manifest, or its recorded counts for a 0.1.0 backup");
		OutPreview.BackupOwnership = TEXT("verified: the backup folder belongs to this job and project");
		break;
	}
	OutPreview.NewerOverlappingJobs = FindLaterOverlappingJobs();

	// The folders: each live folder is parked, then its backup is copied back.
	struct FRestore
	{
		const FString& Live;
		const TCHAR* Backup;
	};
	const FRestore Restores[] =
	{
		{ DestinationDir, TEXT("Replaced/Content") },
		{ DestinationActorsDir, TEXT("Replaced/ExternalActors") },
		{ DestinationObjectsDir, TEXT("Replaced/ExternalObjects") },
		{ SourceDir, TEXT("Source") },
		{ SourceActorsDir, TEXT("ExternalActors") },
		{ SourceObjectsDir, TEXT("ExternalObjects") },
	};
	TArray<DiskSpace::FRollbackFolder> SpaceFolders;
	for (const FRestore& Restore : Restores)
	{
		const FString BackupFolder = Report.BackupDir.IsEmpty() ? FString() : Report.BackupDir / Restore.Backup;
		const FDirStats Live = GetNonMetadataDirStats(Restore.Live);
		const FDirStats Backup = (!BackupFolder.IsEmpty() && IFileManager::Get().DirectoryExists(*BackupFolder)) ? GetNonMetadataDirStats(BackupFolder) : FDirStats();
		if (Live.Files == 0 && Backup.Files == 0)
		{
			continue;
		}
		FAssetMoverRollbackFolder& Folder = OutPreview.Folders.AddDefaulted_GetRef();
		Folder.Live = Restore.Live;
		Folder.LiveFiles = Live.Files;
		Folder.LiveBytes = Live.Bytes;
		Folder.BackupSubdir = Restore.Backup;
		Folder.RestoreFiles = Backup.Files;
		Folder.RestoreBytes = Backup.Bytes;
		DiskSpace::FRollbackFolder& Space = SpaceFolders.AddDefaulted_GetRef();
		Space.LiveDir = Restore.Live;
		Space.LiveBytes = Live.Bytes;
		Space.BackupDir = BackupFolder;
		Space.BackupBytes = Backup.Bytes;
	}
	OutPreview.SpaceForecast = DiskSpace::Forecast(DiskSpace::BuildRollbackPhases(SpaceFolders, JobDir),
		DiskSpace::ReserveBytesFromGigabytes(Options.MinimumFreeSpaceGB));

	// Redirects: the ones this job added are removed, anything that was already there stays.
	for (const FRedirectPair& Pair : GetRedirectsForMove(Job.Source, Job.Destination))
	{
		(Report.bRedirectAdded ? OutPreview.RedirectsRemoved : OutPreview.RedirectsRetained).Add(MakeRedirectLine(Pair.OldRoot, Pair.NewRoot));
	}
	if (Report.bRedirectAdded && !bNeedsIniWrite && bValid)
	{
		OutPreview.Notes.Add(TEXT("DefaultEngine.ini already lacks this job's redirects, so the rollback will not edit it."));
	}

	// Packages that exist now at the destination and will not exist afterwards: the pack itself, less what a replace brings back.
	TSet<FString> Returning;
	const FString ReplacedContent = Report.BackupDir.IsEmpty() ? FString() : Report.BackupDir / TEXT("Replaced/Content");
	if (!ReplacedContent.IsEmpty() && IFileManager::Get().DirectoryExists(*ReplacedContent))
	{
		TArray<FString> BackupFiles;
		IFileManager::Get().FindFilesRecursive(BackupFiles, *ReplacedContent, TEXT("*"), true, false);
		for (FString File : BackupFiles)
		{
			FPaths::NormalizeFilename(File);
			if (FPackageName::IsPackageFilename(File))
			{
				Returning.Add((Job.Destination / FPaths::ChangeExtension(File.Mid(ReplacedContent.Len() + 1), TEXT(""))).ToLower());
			}
		}
	}
	TArray<FString> Disappearing;
	{
		TArray<FString> LiveFiles;
		IFileManager::Get().FindFilesRecursive(LiveFiles, *DestinationDir, TEXT("*"), true, false);
		for (const FString& File : LiveFiles)
		{
			FString PackageName;
			if (FPackageName::IsPackageFilename(File) && FPackageName::TryConvertFilenameToLongPackageName(File, PackageName) && !Returning.Contains(PackageName.ToLower()))
			{
				Disappearing.Add(PackageName);
			}
		}
	}
	Disappearing.Sort();
	OutPreview.PackagesDisappearing = Disappearing;

	if (!Disappearing.IsEmpty())
	{
		IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
		if (IsRunningCommandlet())
		{
			Registry.SearchAllAssets(true);
		}
		const FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
		const TArray<FRedirectPair> Roots = GetRedirectsForMove(Job.Source, Job.Destination);
		TSet<FString> Lines;
		for (const FString& Package : Disappearing)
		{
			TArray<FName> Referencers;
			Registry.GetReferencers(FName(*Package), Referencers);
			for (const FName Referencer : Referencers)
			{
				const FString Name = Referencer.ToString();
				FString Filename;
				if (Roots.ContainsByPredicate([&Name](const FRedirectPair& Pair) { return IsUnderContentPath(Name, Pair.OldRoot) || IsUnderContentPath(Name, Pair.NewRoot); })
					|| !ContentPathToDirectory(Name, Filename) || !FPaths::IsUnderDirectory(Filename, ProjectDir))
				{
					continue;
				}
				if (Lines.Num() < MaxPreviewListed)
				{
					Lines.Add(Name + TEXT(" -> ") + Package);
				}
			}
		}
		OutPreview.ExternalReferencers = Lines.Array();
		OutPreview.ExternalReferencers.Sort();
		if (Lines.Num() >= MaxPreviewListed)
		{
			OutPreview.Notes.Add(FString::Printf(TEXT("Only the first %d referencing assets are listed."), MaxPreviewListed));
		}
	}
	return true;
}

int32 AssetMover::RunRollbackPreview(const FString& JobId, const FAssetMoverRunOptions& Options, FAssetMoverRollbackPreview* OutPreview)
{
	if (!IsValidJobId(JobId))
	{
		UE_LOG(LogAssetMover, Error, TEXT("Invalid job ID '%s'."), *JobId);
		return 1;
	}
	FAssetMoverJob Job;
	Job.JobId = JobId;
	FAssetMoverPipeline Pipeline(Job, Options);
	FAssetMoverRollbackPreview Preview;
	FString Error;
	if (!Pipeline.PreviewRollback(Preview, Error))
	{
		UE_LOG(LogAssetMover, Error, TEXT("%s"), *Error);
		return 1;
	}
	if (OutPreview)
	{
		*OutPreview = Preview;
	}

	const FString OutputDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/RollbackPreviews")) / JobId;
	if (!IsPreviewOutputSeparate(OutputDir, GetJobsDirectory()))
	{
		UE_LOG(LogAssetMover, Error, TEXT("The preview folder %s lies inside the job folders; refusing to write there."), *OutputDir);
		return 1;
	}
	IFileManager::Get().MakeDirectory(*OutputDir, true);
	const bool bSaved = SaveJson(Preview, OutputDir / TEXT("preview.json")) && WriteTextAtomically(OutputDir / TEXT("preview.md"), RenderPreview(Preview));

	UE_LOG(LogAssetMover, Display, TEXT("Rollback preview for %s: %s"), *JobId, Preview.bWouldProceed ? TEXT("a rollback would proceed.") : *FString::Printf(TEXT("a rollback would be refused: %s"), *Preview.Blocker));
	for (const FAssetMoverRollbackFolder& Folder : Preview.Folders)
	{
		UE_LOG(LogAssetMover, Display, TEXT("  %s: parks %d files (%s), restores %d files (%s) from %s"), *Folder.Live, Folder.LiveFiles, *Text::FormatBytes(Folder.LiveBytes),
			Folder.RestoreFiles, *Text::FormatBytes(Folder.RestoreBytes), *Folder.BackupSubdir);
	}
	UE_LOG(LogAssetMover, Display, TEXT("  %d redirects removed, %d kept, %d packages will no longer exist, %d project assets reference them."), Preview.RedirectsRemoved.Num(),
		Preview.RedirectsRetained.Num(), Preview.PackagesDisappearing.Num(), Preview.ExternalReferencers.Num());
	for (const FString& Newer : Preview.NewerOverlappingJobs)
	{
		UE_LOG(LogAssetMover, Warning, TEXT("  Newer job %s changed these folders; roll it back first."), *Newer);
	}
	for (const FString& Note : Preview.Notes)
	{
		UE_LOG(LogAssetMover, Display, TEXT("  %s"), *Note);
	}
	if (!bSaved)
	{
		UE_LOG(LogAssetMover, Error, TEXT("Could not write the preview in %s."), *OutputDir);
		return 1;
	}
	UE_LOG(LogAssetMover, Display, TEXT("Preview written to %s"), *(OutputDir / TEXT("preview.md")));
	return 0;
}
