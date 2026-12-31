#include "AssetMoverPipeline.h"

#include "AssetMoverCore.h"
#include "AssetMoverLog.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"

using namespace AssetMover;

namespace
{
	/**
	 * OS metadata files under Dir last written no later than Cutoff. A v0.1.0 backup counted them in its recorded totals; one written
	 * by the time the job last saved its report was copied with the backup, while one written later (Finder or Explorer opening the
	 * folder) could stand in for a file that went missing.
	 */
	int32 CountMetadataWrittenBy(const FString& Dir, const FDateTime& Cutoff)
	{
		int32 Count = 0;
		IFileManager::Get().IterateDirectoryStatRecursively(*Dir, [&Count, &Cutoff](const TCHAR* Path, const FFileStatData& Stat)
		{
			if (!Stat.bIsDirectory && IsOsMetadataFilename(Path) && Stat.ModificationTime != FDateTime::MinValue() && Stat.ModificationTime <= Cutoff)
			{
				++Count;
			}
			return true;
		});
		return Count;
	}
}

TArray<FString> FAssetMoverPipeline::FindLaterOverlappingJobs() const
{
	TArray<FString> Found;
	TArray<FString> JobIds;
	IFileManager::Get().FindFiles(JobIds, *(GetJobsDirectory() / TEXT("*")), false, true);
	for (const FString& Id : JobIds)
	{
		if (Id == Job.JobId)
		{
			continue;
		}
		FAssetMoverReport Other;
		if (!LoadJson(Other, GetJobDirectory(Id) / TEXT("report.json")) || Other.Job.Source.IsEmpty() || Other.Job.Destination.IsEmpty())
		{
			// When or whether this job changed content cannot be read. If it started deleting a destination (clear-started.txt), the
			// project may be missing content it replaced, as IsUnsafeToRelaunch also assumes. If its report.json exists but is damaged
			// and its job.json still names folders that overlap this job's, it may have moved content into them after this job did.
			// Either way fail closed (DescribeUnreadableJobReport explains). A job with job.json and nothing a run writes never ran:
			// the editor writes job.json alone before a launch that can be cancelled. A job whose report.json is gone but whose folder
			// holds what a run writes (DidJobRun) did run, and may have moved content.
			if (FPaths::FileExists(GetJobDirectory(Id) / TEXT("clear-started.txt")))
			{
				Found.AddUnique(Id);
				continue;
			}
			FAssetMoverJob OtherJob;
			if (DidJobRun(GetJobDirectory(Id))
				&& LoadJson(OtherJob, GetJobDirectory(Id) / TEXT("job.json")) && !OtherJob.Source.IsEmpty() && !OtherJob.Destination.IsEmpty())
			{
				for (const FString& Path : { OtherJob.Source, OtherJob.Destination })
				{
					if (ContentPathsOverlap(Path, Job.Source, true) || ContentPathsOverlap(Path, Job.Destination, true))
					{
						Found.AddUnique(Id);
						break;
					}
				}
			}
			continue;
		}
		if (IsLaterOverlappingJob(Job, Report, Id, Other))
		{
			Found.AddUnique(Id);
		}
	}

	return Found;
}

FString FAssetMoverPipeline::FindLaterOverlappingJob() const
{
	const TArray<FString> Found = FindLaterOverlappingJobs();
	return Found.IsEmpty() ? FString() : Found[0];
}

FString FAssetMoverPipeline::FindOverlappingInterruptedRollback() const
{
	return FindInterruptedRollbackOverlap(Job.Source, Job.Destination, Job.JobId, &Report);
}

bool FAssetMoverPipeline::ValidateRollbackPreconditions(FString& OutDetail, bool& bOutNeedsIniWrite, bool bProbeWrites, ERollbackCheck* OutFailedCheck)
{
	IFileManager& Files = IFileManager::Get();
	ERollbackCheck Phase = ERollbackCheck::Environment;
	bool bPassed = false;
	ON_SCOPE_EXIT
	{
		if (OutFailedCheck)
		{
			*OutFailedCheck = bPassed ? ERollbackCheck::Passed : Phase;
		}
	};
	const TPair<FString, FString> MountChecks[] =
	{
		{ Job.Source, SourceDir },
		{ GetExternalActorsPath(Job.Source), SourceActorsDir },
		{ GetExternalObjectsPath(Job.Source), SourceObjectsDir },
		{ Job.Destination, DestinationDir },
		{ GetExternalActorsPath(Job.Destination), DestinationActorsDir },
		{ GetExternalObjectsPath(Job.Destination), DestinationObjectsDir },
	};
	for (const TPair<FString, FString>& Check : MountChecks)
	{
		if (!IsDirectoryInsideMountContent(Check.Key, Check.Value, OutDetail))
		{
			return false;
		}
	}
	Phase = ERollbackCheck::Backup;
	if (!Job.bBackup || !IsStageDone(TEXT("Backup")) || Report.BackupDir.IsEmpty()
		|| !Files.DirectoryExists(*(Report.BackupDir / TEXT("Source"))))
	{
		OutDetail = TEXT("Rollback requires the completed source backup.");
		return false;
	}
	// A backup folder another job or project has since claimed holds that job's files, which may look like this job's backup
	// (same package names) but are not its bytes. A v0.1.0 backup has no marker and is checked below by its own records.
	Phase = ERollbackCheck::Ownership;
	{
		FString OwnerReason;
		if (!CheckBackupOwnerMarker(Report.BackupDir, Job.JobId, OwnerReason))
		{
			OutDetail = TEXT("Rollback blocked: ") + OwnerReason;
			return false;
		}
	}
	// Another job's rollback that stopped part way has parked or half-restored folders that overlap this job's. Restoring this
	// job's backup over them would make that rollback unable to finish (it checks the folders it parked are still empty).
	Phase = ERollbackCheck::Overlap;
	{
		const FString InterruptedRollback = FindOverlappingInterruptedRollback();
		if (!InterruptedRollback.IsEmpty())
		{
			OutDetail = FString::Printf(TEXT("The rollback of job %s did not finish and touches these folders. Run its rollback again first; if its report is missing or damaged, repair or delete %s."),
				*InterruptedRollback, *GetJobDirectory(InterruptedRollback));
			return false;
		}
	}
	Phase = ERollbackCheck::Backup;
	const FString ManifestPath = JobDir / TEXT("backup-manifest.json");
	TArray<FString> AllowedRestoreSubdirs;
	const bool bModernBackup = FPaths::FileExists(ManifestPath) || !Report.BackupRoots.IsEmpty();
	if (bModernBackup)
	{
		bool bHasSource = false;
		for (const FAssetMoverBackupRoot& BackupRoot : Report.BackupRoots)
		{
			bHasSource |= BackupRoot.Subdir == TEXT("Source");
			AllowedRestoreSubdirs.AddUnique(BackupRoot.Subdir);
			const FString RequiredPath = Report.BackupDir / BackupRoot.Subdir;
			if (!Files.DirectoryExists(*RequiredPath))
			{
				OutDetail = FString::Printf(TEXT("Rollback blocked: expected backup folder %s is missing."), *RequiredPath);
				return false;
			}
		}
		if (!Report.BackupRoots.IsEmpty() && !bHasSource)
		{
			OutDetail = TEXT("Rollback blocked: backup metadata is missing the Source entry.");
			return false;
		}
		if (AllowedRestoreSubdirs.IsEmpty())
		{
			AllowedRestoreSubdirs = Report.BackedUpSubdirs;
		}
		FAssetMoverBackupManifest Manifest;
		if (!LoadJson(Manifest, ManifestPath))
		{
			OutDetail = FString::Printf(TEXT("Rollback blocked: backup manifest %s is missing or unreadable."), *ManifestPath);
			return false;
		}
		FString VerifyError;
		const bool bManifestOk = RunBlocking([this, &Manifest, &VerifyError, &AllowedRestoreSubdirs]()
		{
			return VerifyBackupManifest(Report.BackupDir, Manifest, VerifyError, &AllowedRestoreSubdirs);
		});
		if (!bManifestOk)
		{
			OutDetail = VerifyError;
			return false;
		}
	}
	else
	{
		// Legacy v0.1.0 reports without backup-manifest.json / BackupRoots: require a readable inventory and verify
		// per-root counts as well as the total file count recorded by the Backup stage.
		// v0.1.0 counted all files (including OS metadata such as .DS_Store) via GetDirStats/FindFilesRecursive, so
		// compare against GetDirStats here to avoid falsely refusing intact v0.1.0 backups.
		if (!bInventoryLoaded)
		{
			OutDetail = FString::Printf(TEXT("Rollback blocked: %s is missing or unreadable, so legacy backup completeness cannot be verified."), *(JobDir / TEXT("inventory.json")));
			return false;
		}
		for (const TCHAR* Subdir : { TEXT("Source"), TEXT("ExternalActors"), TEXT("ExternalObjects"), TEXT("Replaced/Content"), TEXT("Replaced/ExternalActors"), TEXT("Replaced/ExternalObjects") })
		{
			const FString LinkCheckPath = Report.BackupDir / Subdir;
			TArray<FString> Listed;
			if (Files.DirectoryExists(*LinkCheckPath) && (HasLinkedPathComponent(LinkCheckPath, Report.BackupDir) || !ListFilesWithoutLinks(LinkCheckPath, Listed)))
			{
				OutDetail = FString::Printf(TEXT("Backup verification failed: backup folder %s contains a symbolic link, reparse point, or unreadable entry."), *LinkCheckPath);
				return false;
			}
		}
		// The last save of the v0.1.0 report bounds when its backup was written (LegacyUpdatedUtc: UpdatedUtc before this version
		// touched it). Without it no metadata file is known to be part of the backup. UpdatedUtc stands in only for a report this
		// version has not saved yet; once it has, an empty LegacyUpdatedUtc means the old save time is unknown.
		FDateTime BackupWrittenBy = FDateTime::MinValue();
		if (!Report.bLegacyUpdatedUnknown)
		{
			FDateTime::ParseIso8601(*(Report.LegacyUpdatedUtc.IsEmpty() ? Report.UpdatedUtc : Report.LegacyUpdatedUtc), BackupWrittenBy);
		}
		const auto CheckMinFiles = [&](const FString& Subdir, int32 MinFiles, bool bExcludeMetadata = false) -> bool
		{
			const FString RequiredPath = Report.BackupDir / Subdir;
			if (!Files.DirectoryExists(*RequiredPath))
			{
				OutDetail = FString::Printf(TEXT("Rollback blocked: expected backup folder %s is missing."), *RequiredPath);
				return false;
			}
			const int32 ActualFiles = GetDirStats(RequiredPath).Files;
			if (ActualFiles < MinFiles)
			{
				OutDetail = FString::Printf(TEXT("Rollback blocked: backup folder %s has %d files, fewer than the %d recorded before the move."),
					*RequiredPath, ActualFiles, MinFiles);
				return false;
			}
			if (bExcludeMetadata && GetNonMetadataDirStats(RequiredPath).Files + CountMetadataWrittenBy(RequiredPath, BackupWrittenBy) < MinFiles)
			{
				// Actor and object files are not checked one by one for a v0.1.0 backup, so an OS metadata file added after the job
				// could stand in for one; metadata files the backup itself copied count.
				OutDetail = FString::Printf(TEXT("Rollback blocked: backup folder %s holds %d files, including OS metadata files added after the move, so it cannot be confirmed that all %d recorded files are present. Check the folder by hand and copy the files back yourself."),
					*RequiredPath, ActualFiles, MinFiles);
				return false;
			}
			return true;
		};
		if (!CheckMinFiles(TEXT("Source"), FMath::Max(1, Inventory.ContentFiles)))
		{
			return false;
		}
		if (Inventory.ExternalActorFiles > 0 && !CheckMinFiles(TEXT("ExternalActors"), Inventory.ExternalActorFiles, true))
		{
			return false;
		}
		if (Inventory.ExternalObjectFiles > 0 && !CheckMinFiles(TEXT("ExternalObjects"), Inventory.ExternalObjectFiles, true))
		{
			return false;
		}
		for (const FString& Subdir : Report.BackedUpSubdirs)
		{
			if (!CheckMinFiles(Subdir, 0))
			{
				return false;
			}
		}
		const bool bReplaceNothingExisted = Report.Warnings.ContainsByPredicate([](const FString& Warning)
		{
			return Warning.Contains(TEXT("nothing will be replaced"));
		});
		if (Job.bReplaceExisting && IsStageDone(TEXT("ClearDestination")) && !bReplaceNothingExisted)
		{
			const bool bHaveAnyReplaced = Files.DirectoryExists(*(Report.BackupDir / TEXT("Replaced/Content")))
				|| Files.DirectoryExists(*(Report.BackupDir / TEXT("Replaced/ExternalActors")))
				|| Files.DirectoryExists(*(Report.BackupDir / TEXT("Replaced/ExternalObjects")));
			if (!bHaveAnyReplaced)
			{
				OutDetail = FString::Printf(TEXT("Rollback blocked: this replace job has no Replaced backup under %s."), *Report.BackupDir);
				return false;
			}
		}
		// v0.1.0 StageBackup recorded "<N> files, ..." in its stage Detail (covering Source + Replaced/*).
		if (const FAssetMoverStage* BackupStage = Report.Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("Backup"); }))
		{
			const int32 SpaceIdx = BackupStage->Detail.Find(TEXT(" files,"));
			if (SpaceIdx > 0)
			{
				const int32 RecordedTotal = FCString::Atoi(*BackupStage->Detail.Left(SpaceIdx));
				if (RecordedTotal > 0)
				{
					const int32 ActualTotal = GetDirStats(Report.BackupDir).Files;
					if (ActualTotal < RecordedTotal)
					{
						OutDetail = FString::Printf(TEXT("Rollback blocked: backup folder %s has %d files total, fewer than the %d files recorded by Backup."),
							*Report.BackupDir, ActualTotal, RecordedTotal);
						return false;
					}
					if (Job.bReplaceExisting && IsStageDone(TEXT("ClearDestination")) && !bReplaceNothingExisted)
					{
						const int32 ExpectedReplacedFiles = RecordedTotal - Inventory.ContentFiles - Inventory.ExternalActorFiles - Inventory.ExternalObjectFiles;
						if (ExpectedReplacedFiles > 0)
						{
							const int32 ActualReplacedFiles = GetDirStats(Report.BackupDir / TEXT("Replaced")).Files;
							const int32 ActualRealReplaced = GetNonMetadataDirStats(Report.BackupDir / TEXT("Replaced")).Files
								+ CountMetadataWrittenBy(Report.BackupDir / TEXT("Replaced"), BackupWrittenBy);
							if (ActualReplacedFiles >= ExpectedReplacedFiles && ActualRealReplaced < ExpectedReplacedFiles)
							{
								OutDetail = FString::Printf(TEXT("Rollback blocked: backup folder %s holds %d files, including %d OS metadata file(s) added after the move, so it cannot be confirmed that all %d replaced files are present. Check the folder by hand and copy the files back yourself."),
									*(Report.BackupDir / TEXT("Replaced")), ActualReplacedFiles, ActualReplacedFiles - ActualRealReplaced, ExpectedReplacedFiles);
								return false;
							}
							if (ActualReplacedFiles < ExpectedReplacedFiles)
							{
								OutDetail = FString::Printf(TEXT("Rollback blocked: backup folder %s has %d files, fewer than the %d replaced files recorded by Backup."),
									*(Report.BackupDir / TEXT("Replaced")), ActualReplacedFiles, ExpectedReplacedFiles);
								return false;
							}
						}
					}
				}
			}
		}
		const FString SourceBackupDir = Report.BackupDir / TEXT("Source");
		const FString SourcePrefix = NormalizeContentPath(Job.Source) + TEXT("/");
		for (const FAssetMoverPackage& Package : Inventory.Packages)
		{
			const FString NormalizedPkg = NormalizeContentPath(Package.PackageName);
			const FString Rel = NormalizedPkg.StartsWith(SourcePrefix, ESearchCase::IgnoreCase)
				? NormalizedPkg.Mid(SourcePrefix.Len())
				: FString();
			const FString Ext = Package.bIsMap ? FPackageName::GetMapPackageExtension() : FPackageName::GetAssetPackageExtension();
			const FString ExpectedFile = SourceBackupDir / Rel + Ext;
			if (Rel.IsEmpty() || !FPaths::IsUnderDirectory(ExpectedFile, SourceBackupDir) || !Files.FileExists(*ExpectedFile))
			{
				OutDetail = FString::Printf(TEXT("Rollback blocked: expected backup package %s is missing."), *Package.PackageName);
				return false;
			}
		}
	}
	Phase = ERollbackCheck::Overlap;
	const FString LaterJob = FindLaterOverlappingJob();
	if (!LaterJob.IsEmpty())
	{
		const FString Unreadable = DescribeUnreadableJobReport(LaterJob);
		OutDetail = !Unreadable.IsEmpty()
			? Unreadable
			: FString::Printf(TEXT("Job %s also changed these folders after this job did. Roll it back before %s. If it moved folders of a plugin that is not enabled now, enable the plugin and restart the editor to roll it back."), *LaterJob, *Job.JobId);
		return false;
	}

	Phase = ERollbackCheck::Configuration;
	const FString Before = JobDir / TEXT("DefaultEngine.ini.before");
	const bool bHaveIniBackup = FPaths::FileExists(Before);
	bOutNeedsIniWrite = false;
	if (Report.bRedirectAdded && !bHaveIniBackup)
	{
		OutDetail = TEXT("The job added redirects but its original configuration is missing.");
		return false;
	}
	const FString Ini = GetDefaultEngineIniPath();
	const TArray<FRedirectPair> Redirects = GetRedirectsForMove(Job.Source, Job.Destination);
	bool bNeedsIniWrite = false;
	if (bHaveIniBackup)
	{
		if (!RemoveOwnedRedirects(Ini, Before, Redirects, false, OutDetail, &bNeedsIniWrite))
		{
			return false;
		}
		bOutNeedsIniWrite = bNeedsIniWrite;
		if (bNeedsIniWrite && FPaths::FileExists(Ini))
		{
			if (bProbeWrites)
			{
				if (!CanWriteFile(Ini, OutDetail))
				{
					return false;
				}
			}
			else if (Files.IsReadOnly(*Ini))
			{
				OutDetail = FString::Printf(TEXT("%s is read-only. Check it out or make it writable before moving."), *Ini);
				return false;
			}
		}
	}
	bPassed = true;
	return true;
}

bool FAssetMoverPipeline::StageRollback(FString& OutDetail, bool& bOutSkipped)
{
	IFileManager& Files = IFileManager::Get();
	if (IsAnyEditorRunning(nullptr, Options.bIgnoreRunningEditors))
	{
		OutDetail = TEXT("Close this project's editor and let workers finish before rolling back.");
		return false;
	}
	bool bNeedsIniWrite = false;
	if (!ValidateRollbackPreconditions(OutDetail, bNeedsIniWrite, /*bProbeWrites=*/true))
	{
		return false;
	}
	const FString Before = JobDir / TEXT("DefaultEngine.ini.before");
	const bool bHaveIniBackup = FPaths::FileExists(Before);
	const FString Ini = GetDefaultEngineIniPath();
	const TArray<FRedirectPair> Redirects = GetRedirectsForMove(Job.Source, Job.Destination);

	const FString Root = JobDir / TEXT("rollback");
	if (!WriteTextAtomically(Root / TEXT("started.txt"), Job.JobId))
	{
		OutDetail = TEXT("Could not start the rollback journal.");
		return false;
	}
	struct FRestore
	{
		FString Live;
		FString Backup;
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
	SetProgress(0, UE_ARRAY_COUNT(Restores), Job.Source, TEXT("Putting the pack back from the backup"));
	// File work runs off the game thread so the progress window keeps drawing; it touches only this stage's locals.
	const bool bRestored = RunBlocking([this, &Files, &Restores, &Root, &OutDetail]()
	{
	for (const FRestore& Restore : Restores)
	{
		const FString Backup = Report.BackupDir / Restore.Backup;
		const FString Parked = Root / TEXT("Previous") / Restore.Backup;
		const FString Marker = Parked + TEXT(".parked");
		if (!FPaths::FileExists(Marker))
		{
			if ((Files.DirectoryExists(*Restore.Live) || HasPendingDirectoryMove(Restore.Live, Parked))
				&& !MoveDirectory(Restore.Live, Parked, OutDetail))
			{
				return false;
			}
			if (!WriteTextAtomically(Marker, Restore.Live))
			{
				OutDetail = FString::Printf(TEXT("Could not checkpoint rollback of %s."), *Restore.Live);
				return false;
			}
		}
		const bool bHaveBackup = Files.DirectoryExists(*Backup);
		if (Files.DirectoryExists(*Restore.Live))
		{
			if (!bHaveBackup || !HaveIdenticalFiles(Backup, Restore.Live))
			{
				OutDetail = FString::Printf(TEXT("%s changed during rollback. Its current files were kept."), *Restore.Live);
				return false;
			}
		}
		else if (bHaveBackup)
		{
			const FString Staged = Restore.Live + TEXT(".assetmover-restore-") + Job.JobId.Right(12);
			if (!DeleteDirectory(Staged, OutDetail) || !CopyDirectory(Backup, Staged, OutDetail)
				|| !MoveDirectory(Staged, Restore.Live, OutDetail))
			{
				return false;
			}
		}
	}
	return true;
	});
	if (!bRestored)
	{
		bUnsafeToRelaunch = true;
		return false;
	}
	if (bHaveIniBackup && bNeedsIniWrite && !RemoveOwnedRedirects(Ini, Before, Redirects, true, OutDetail))
	{
		bUnsafeToRelaunch = true;
		return false;
	}

	// Clean up any cross-volume staging leftovers from an interrupted Move so a later move of the same pack succeeds.
	const TPair<FString, FString> MovePairs[] =
	{
		{ SourceDir, DestinationDir },
		{ SourceActorsDir, DestinationActorsDir },
		{ SourceObjectsDir, DestinationObjectsDir },
	};
	for (const TPair<FString, FString>& Pair : MovePairs)
	{
		FString CleanupError;
		if (!CleanupDirectoryMoveArtifacts(Pair.Key, Pair.Value, CleanupError))
		{
			UE_LOG(LogAssetMover, Warning, TEXT("Rollback restored files, but staging cleanup failed: %s"), *CleanupError);
			Report.Warnings.AddUnique(FString::Printf(TEXT("Staging cleanup after rollback could not finish: %s"), *CleanupError));
		}
	}

	// Folders the move created to hold the pack, such as /Game/ThirdParty, would be left empty.
	FString Mount, Relative, MountDir;
	if (SplitMount(Job.Destination, Mount, Relative) && FPackageName::TryConvertLongPackageNameToFilename(Mount, MountDir))
	{
		MountDir = FPaths::ConvertRelativePathToFull(MountDir);
		FPaths::NormalizeDirectoryName(MountDir);
		for (const FString& Directory : { DestinationDir, DestinationActorsDir, DestinationObjectsDir })
		{
			PruneEmptyParents(Directory, MountDir);
		}
	}
	Files.Delete(*(JobDir / TEXT("restore-in-progress.txt")), false, true, true);
	Files.Delete(*(JobDir / TEXT("restore-complete.txt")), false, true, true);
	OutDetail = FString::Printf(TEXT("Restored the original pack and any replaced content. Previous live files are in %s."), *Root);
	return true;
}
