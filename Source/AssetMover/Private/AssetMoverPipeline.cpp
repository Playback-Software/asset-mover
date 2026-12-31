#include "AssetMoverPipeline.h"

#include "AssetMoverBaseline.h"
#include "AssetMoverCore.h"
#include "AssetMoverDiskSpace.h"
#include "AssetMoverIntegrity.h"
#include "AssetMoverLog.h"
#include "AssetMoverPortability.h"
#include "AssetMoverRetry.h"
#include "AssetMoverSettings.h"
#include "AssetMoverText.h"
#include "AssetMoverUpdateReview.h"
#include "AssetMoverWriteAccess.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Async/Async.h"
#include "Engine/Level.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/PackageName.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "Misc/SecureHash.h"

#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#elif PLATFORM_UNIX || PLATFORM_MAC
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>
#endif

#if PLATFORM_LINUX || PLATFORM_MAC
#include <signal.h>
#endif

using namespace AssetMover;

namespace
{
	/** Starts each warning BuildReportAfterRefusedRollback adds; a later resume of the move drops them. */
	const TCHAR* const RefusedRollbackWarningPrefix = TEXT("A rollback was refused and changed nothing: ");
}

namespace
{
	const TCHAR* StatusSucceeded = TEXT("succeeded");
	const TCHAR* StatusWithWarnings = TEXT("succeeded_with_warnings");

	/**
	 * How long a process may stay in EProcessState::Exiting (or, for a child, linger after its log closed) before it is
	 * ended. An ordinary exit gets from there to gone in a second or two.
	 */
	constexpr double ProcessExitGraceSeconds = 20.0;

	bool IsPackageFile(const FString& Filename)
	{
		return Filename.EndsWith(FPackageName::GetAssetPackageExtension(), ESearchCase::IgnoreCase)
			|| Filename.EndsWith(FPackageName::GetMapPackageExtension(), ESearchCase::IgnoreCase);
	}

	bool IsScannedForOldPaths(const FString& Filename)
	{
		return IsPackageFile(Filename) || Filename.EndsWith(TEXT(".uexp"), ESearchCase::IgnoreCase);
	}

	FString DescribeItem(const FAssetMoverWorkerItem& Item)
	{
		if (Item.Messages.IsEmpty())
		{
			return FString::Printf(TEXT("%s (%s)"), *Item.PackageName, *Item.Result);
		}
		// "Needs <package>, which is not in the project." says why better than the loader's own first message.
		const FString* Needs = Item.Messages.FindByPredicate([](const FString& Message) { return Message.StartsWith(TEXT("Needs ")); });
		return FString::Printf(TEXT("%s (%s: %s)"), *Item.PackageName, *Item.Result, Needs ? **Needs : *Item.Messages[0]);
	}

	/** Rough share of a run's time each stage takes, for the overall progress bar. */
	float GetStageWeight(const FString& Name)
	{
		static const TMap<FString, float> Weights =
		{
			{ TEXT("WaitForEditor"), 1.f }, { TEXT("Preflight"), 2.f }, { TEXT("Backup"), 4.f }, { TEXT("ClearDestination"), 1.f },
			{ TEXT("Move"), 1.f }, { TEXT("Redirect"), 0.5f }, { TEXT("ResaveAssets"), 30.f }, { TEXT("RehomeActors"), 25.f },
			{ TEXT("ResaveMaps"), 15.f }, { TEXT("Verify"), 20.f },
			{ TEXT("Rollback"), 6.f },
		};
		const float* Weight = Weights.Find(Name);
		return Weight ? *Weight : 1.f;
	}

	/**
	 * True while a map restore in JobDir has not finished: restore-in-progress.txt exists and restore-complete.txt (written when the
	 * marker could not be removed after a successful restore) does not record the same map.
	 */
	bool IsMapRestoreUnfinished(const FString& JobDir)
	{
		FString InProgress;
		if (!FFileHelper::LoadFileToString(InProgress, *(JobDir / TEXT("restore-in-progress.txt"))))
		{
			return FPaths::FileExists(JobDir / TEXT("restore-in-progress.txt"));
		}
		FString Complete;
		return !FFileHelper::LoadFileToString(Complete, *(JobDir / TEXT("restore-complete.txt")))
			|| !Complete.TrimStartAndEnd().Equals(InProgress.TrimStartAndEnd(), ESearchCase::CaseSensitive);
	}

	/** The process recorded in a job's progress.json, when it is still running and is not this one. */
	bool IsJobProcessAlive(const FString& JobDir)
	{
		return AssetMover::IsJobRunning(FPaths::GetCleanFilename(JobDir));
	}

	FString PackageInProblem(const FString& Problem)
	{
		const int32 Separator = Problem.Find(TEXT(" ("));
		return Separator == INDEX_NONE ? Problem : Problem.Left(Separator);
	}

	/** True when Path is, or lies inside, Root after links are resolved. */
	bool IsCanonicallyInside(const FString& Path, const FString& Root)
	{
		const FString CanonPath = CanonicalProjectPath(Path);
		const FString CanonRoot = CanonicalProjectPath(Root);
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
		return CanonPath.Equals(CanonRoot, Case) || FPaths::IsUnderDirectory(CanonPath, CanonRoot);
	}

	/**
	 * True when Directory is, or lies inside, any folder the editor scans as assets: a mounted content root, the project's
	 * Content folder (even before it is mounted), or the Content folder of a discovered plugin that may hold content (even a
	 * disabled one, whose files would be scanned once it is enabled).
	 */
	bool IsInsideAnyContentRootImpl(const FString& Directory)
	{
		TArray<FString> RootDirs;
		TArray<FString> RootPaths;
		FPackageName::QueryRootContentPaths(RootPaths);
		for (const FString& RootPath : RootPaths)
		{
			FString RootDir;
			if (FPackageName::TryConvertLongPackageNameToFilename(RootPath, RootDir))
			{
				RootDirs.Add(MoveTemp(RootDir));
			}
		}
		RootDirs.Add(FPaths::ProjectContentDir());
		for (const TSharedRef<IPlugin>& Plugin : IPluginManager::Get().GetDiscoveredPlugins())
		{
			if (Plugin->CanContainContent())
			{
				RootDirs.Add(Plugin->GetContentDir());
			}
		}

		const FString CanonDirectory = CanonicalProjectPath(Directory);
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
		for (const FString& RootDir : RootDirs)
		{
			if (RootDir.IsEmpty())
			{
				continue;
			}
			const FString CanonRoot = CanonicalProjectPath(RootDir);
			if (CanonDirectory.Equals(CanonRoot, Case) || FPaths::IsUnderDirectory(CanonDirectory, CanonRoot))
			{
				return true;
			}
		}
		return false;
	}

	/**
	 * Removes one map's snapshot files and the snapshot folder when nothing else is in it. A map nested under another map's
	 * folder keeps its own snapshot below this one, so the folder is never deleted recursively.
	 */
	bool RemoveMapSnapshotImpl(const FString& SnapshotDir, const FString& SnapshotsRoot, FString& OutError)
	{
		// A linked folder is removed as a link; nothing below it is touched.
		const FString ParentDir = FPaths::GetPath(SnapshotDir);
		if (HasLinkedPathComponent(ParentDir, SnapshotsRoot))
		{
			OutError = FString::Printf(TEXT("%s is reached through a symbolic link or reparse point, so it was not touched."), *SnapshotDir);
			return false;
		}
		if (HasLinkedPathComponent(SnapshotDir, SnapshotDir))
		{
			return DeleteDirectory(SnapshotDir, OutError);
		}
		IFileManager& FileManager = IFileManager::Get();
		for (const TCHAR* Part : { TEXT("MapFiles"), TEXT("ExternalActors"), TEXT("ExternalObjects") })
		{
			const FString PartDir = SnapshotDir / Part;
			// A map nested under this one keeps its own snapshot below this folder; a part folder holding one is not ours to delete.
			TArray<FString> NestedMarkers;
			FileManager.FindFilesRecursive(NestedMarkers, *PartDir, TEXT("complete.txt"), true, false, false);
			FileManager.FindFilesRecursive(NestedMarkers, *PartDir, TEXT("committed.txt"), true, false, false);
			if (!NestedMarkers.IsEmpty())
			{
				OutError = FString::Printf(TEXT("%s holds another map's snapshot, so it was not deleted."), *PartDir);
				return false;
			}
			if (!DeleteDirectory(PartDir, OutError))
			{
				return false;
			}
		}
		const FString Complete = SnapshotDir / TEXT("complete.txt");
		if (FileManager.FileExists(*Complete))
		{
			OutError = FString::Printf(TEXT("%s is still present."), *Complete);
			return false;
		}
		const FString Committed = SnapshotDir / TEXT("committed.txt");
		if (FileManager.FileExists(*Committed) && !FileManager.Delete(*Committed, false, true, true))
		{
			OutError = FString::Printf(TEXT("Could not delete %s."), *Committed);
			return false;
		}
		// OS metadata (.DS_Store, Thumbs.db) and half-written marker temp files are not part of a snapshot and would keep the
		// folder from being removed.
		TArray<FString> TopFiles;
		FileManager.FindFiles(TopFiles, *(SnapshotDir / TEXT("*")), true, false);
		for (const FString& TopFile : TopFiles)
		{
			if (IsOsMetadataFilename(TopFile) || TopFile.StartsWith(TEXT("complete.txt.tmp")) || TopFile.StartsWith(TEXT("committed.txt.tmp")))
			{
				FileManager.Delete(*(SnapshotDir / TopFile), false, true, true);
			}
		}
		FileManager.DeleteDirectory(*SnapshotDir, false, false);
		if (FileManager.DirectoryExists(*SnapshotDir))
		{
			// What remains is empty folders left by nested maps' cleaned-up snapshots (removed here), a nested map's own snapshot
			// (kept on purpose), or something that should not be here.
			TArray<FString> Leftover;
			FileManager.FindFilesRecursive(Leftover, *SnapshotDir, TEXT("*"), true, false, false);
			// OS metadata (for example a .DS_Store Finder wrote into a leftover empty folder) is not a snapshot file.
			Leftover.RemoveAll([](const FString& File) { return IsOsMetadataFilename(File); });
			if (Leftover.IsEmpty())
			{
				if (!DeleteDirectory(SnapshotDir, OutError))
				{
					return false;
				}
			}
			else
			{
				const bool bNested = Leftover.ContainsByPredicate([](const FString& File)
				{
					const FString Name = FPaths::GetCleanFilename(File);
					return Name == TEXT("complete.txt") || Name == TEXT("committed.txt");
				});
				if (!bNested)
				{
					OutError = FString::Printf(TEXT("%s still holds files after its snapshot was removed."), *SnapshotDir);
					return false;
				}
			}
		}
		return true;
	}

	bool ArePathsCanonicallyOverlapping(const FString& SourcePath, const FString& DestPath)
	{
		const FString CanonSource = CanonicalProjectPath(SourcePath);
		const FString CanonDest = CanonicalProjectPath(DestPath);
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
		return CanonSource.Equals(CanonDest, Case)
			|| FPaths::IsUnderDirectory(CanonSource, CanonDest)
			|| FPaths::IsUnderDirectory(CanonDest, CanonSource);
	}

	/**
	 * Creates Path holding Text only if nothing exists there yet, in one exclusive create, so two processes can never both
	 * succeed. bOutExisted is set when the create failed because the file was already there.
	 * (IFileManager::CreateFileWriter ignores FILEWRITE_NoReplaceExisting and truncates an existing file.)
	 */
	bool CreateFileExclusively(const FString& Path, const FString& Text, bool& bOutExisted)
	{
		bOutExisted = false;
		const FTCHARToUTF8 Utf8(*Text);
		const FString FullPath = FPaths::ConvertRelativePathToFull(Path);
#if PLATFORM_WINDOWS
		// The extended-length form, as Unreal's own file layer uses, so a backup folder deeper than MAX_PATH can still be claimed.
		FString WinPath = FullPath;
		FPaths::MakePlatformFilename(WinPath);
		if (!WinPath.StartsWith(TEXT("\\\\?\\")))
		{
			WinPath = CollapseDuplicateBackslashes(WinPath);
			WinPath = WinPath.StartsWith(TEXT("\\\\")) ? TEXT("\\\\?\\UNC\\") + WinPath.Mid(2) : TEXT("\\\\?\\") + WinPath;
		}
		const HANDLE Handle = CreateFileW(*WinPath, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (Handle == INVALID_HANDLE_VALUE)
		{
			const DWORD Error = GetLastError();
			bOutExisted = Error == ERROR_FILE_EXISTS || Error == ERROR_ALREADY_EXISTS;
			return false;
		}
		DWORD Written = 0;
		const bool bWritten = WriteFile(Handle, Utf8.Get(), static_cast<DWORD>(Utf8.Length()), &Written, nullptr) != 0
			&& Written == static_cast<DWORD>(Utf8.Length());
		const bool bFlushed = FlushFileBuffers(Handle) != 0;
		const bool bClosed = CloseHandle(Handle) != 0;
		if (bWritten && bFlushed && bClosed)
		{
			return true;
		}
#elif PLATFORM_UNIX || PLATFORM_MAC
		const int Descriptor = ::open(TCHAR_TO_UTF8(*FullPath), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
		if (Descriptor < 0)
		{
			bOutExisted = errno == EEXIST;
			return false;
		}
		const char* Data = Utf8.Get();
		int64 Remaining = Utf8.Length();
		bool bWritten = true;
		while (Remaining > 0)
		{
			const ssize_t Count = ::write(Descriptor, Data, static_cast<size_t>(Remaining));
			if (Count < 0 && errno == EINTR)
			{
				continue;
			}
			if (Count <= 0)
			{
				bWritten = false;
				break;
			}
			Data += Count;
			Remaining -= Count;
		}
		const bool bSynced = ::fsync(Descriptor) == 0;
		const bool bClosed = ::close(Descriptor) == 0;
		if (bWritten && bSynced && bClosed)
		{
			return true;
		}
#else
		// No exclusive create on this platform: check, then write. Not atomic between processes.
		if (IFileManager::Get().FileSize(*FullPath) >= 0)
		{
			bOutExisted = true;
			return false;
		}
		if (FFileHelper::SaveStringToFile(Text, *FullPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
			return true;
		}
#endif
		// A half-written file would later read as a damaged marker; this process created it, so it is ours to remove.
		IFileManager::Get().Delete(*FullPath, false, true, true);
		return false;
	}
}

bool AssetMover::RemoveMapSnapshot(const FString& SnapshotDir, const FString& SnapshotsRoot, FString& OutError)
{
	return RemoveMapSnapshotImpl(SnapshotDir, SnapshotsRoot, OutError);
}

void AssetMover::SaveOptionsToJob(const FAssetMoverRunOptions& Options, FAssetMoverJob& InOutJob)
{
	InOutJob.bHasSavedOptions = true;
	InOutJob.LocalChanges = Options.LocalChanges == EAssetMoverLocalChangesPolicy::Block ? TEXT("Block")
		: Options.LocalChanges == EAssetMoverLocalChangesPolicy::Allow ? TEXT("Allow") : TEXT("Warn");
	InOutJob.Portability = Portability::ToString(Options.Portability);
	InOutJob.PathLengthBudget = Options.PathLengthBudget;
	InOutJob.bStrictPathLength = Options.bStrictPathLength;
	InOutJob.bCheckWriteAccess = Options.bCheckWriteAccess;
	InOutJob.SourceControl = WriteAccess::ToString(Options.SourceControl);
	InOutJob.MinimumFreeSpaceGB = Options.MinimumFreeSpaceGB;
	InOutJob.bVerifyActorIdentity = Options.bVerifyActorIdentity;
}

void AssetMover::ApplySavedOptionsFromJob(const FAssetMoverJob& Job, FAssetMoverRunOptions& InOutOptions)
{
	if (!Job.bHasSavedOptions)
	{
		return;
	}
	if (!InOutOptions.bLocalChangesSet && !Job.LocalChanges.IsEmpty())
	{
		if (Job.LocalChanges.Equals(TEXT("Block"), ESearchCase::IgnoreCase)) { InOutOptions.LocalChanges = EAssetMoverLocalChangesPolicy::Block; }
		else if (Job.LocalChanges.Equals(TEXT("Allow"), ESearchCase::IgnoreCase)) { InOutOptions.LocalChanges = EAssetMoverLocalChangesPolicy::Allow; }
		else if (Job.LocalChanges.Equals(TEXT("Warn"), ESearchCase::IgnoreCase)) { InOutOptions.LocalChanges = EAssetMoverLocalChangesPolicy::Warn; }
	}
	if (!InOutOptions.bPortabilitySet && !Job.Portability.IsEmpty())
	{
		Portability::TryParseTarget(Job.Portability, InOutOptions.Portability);
	}
	if (!InOutOptions.bPathLengthBudgetSet && Job.PathLengthBudget >= 64 && Job.PathLengthBudget <= 32000)
	{
		InOutOptions.PathLengthBudget = Job.PathLengthBudget;
	}
	if (!InOutOptions.bStrictPathLengthSet)
	{
		InOutOptions.bStrictPathLength = Job.bStrictPathLength;
	}
	if (!InOutOptions.bCheckWriteAccessSet)
	{
		InOutOptions.bCheckWriteAccess = Job.bCheckWriteAccess;
	}
	if (!InOutOptions.bSourceControlSet && !Job.SourceControl.IsEmpty())
	{
		WriteAccess::TryParseMode(Job.SourceControl, InOutOptions.SourceControl);
	}
	if (!InOutOptions.bMinimumFreeSpaceGBSet && Job.MinimumFreeSpaceGB >= 0 && Job.MinimumFreeSpaceGB <= 4096)
	{
		InOutOptions.MinimumFreeSpaceGB = Job.MinimumFreeSpaceGB;
	}
	if (!InOutOptions.bVerifyActorIdentitySet)
	{
		InOutOptions.bVerifyActorIdentity = Job.bVerifyActorIdentity;
	}
}

bool AssetMover::IsInsideAnyContentRoot(const FString& Directory)
{
	return IsInsideAnyContentRootImpl(Directory);
}

bool AssetMover::ClaimBackupFolder(const FString& BackupRoot, const FString& JobId, const FString& ProjectIdentity, FString& OutError, bool bAdoptUnmarkedFolder)
{
	IFileManager& FileManager = IFileManager::Get();
	const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
	const FString MarkerName = TEXT("asset-mover-backup.txt");
	const FString Marker = BackupRoot / MarkerName;
	const FString TempPrefix = MarkerName + TEXT(".tmp");
	const FString Choose = FString::Printf(TEXT("Choose another job id or backup directory, or delete %s by hand if you are sure nothing in it is needed."), *BackupRoot);

	// The job id is a single folder name, so the backup folder itself is the only path component this job owns. Deleting through
	// a linked backup folder would delete whatever it points at.
	if (HasLinkedPathComponent(BackupRoot, BackupRoot))
	{
		OutError = FString::Printf(TEXT("The backup folder %s is a symbolic link or reparse point, so nothing was written or deleted. %s"), *BackupRoot, *Choose);
		return false;
	}
	if (FileManager.FileExists(*BackupRoot))
	{
		OutError = FString::Printf(TEXT("%s is a file, not a backup folder, so nothing was written. %s"), *BackupRoot, *Choose);
		return false;
	}

	auto CheckMarker = [&]() -> bool
	{
		FString MarkerText;
		if (!FFileHelper::LoadFileToString(MarkerText, *Marker))
		{
			OutError = FString::Printf(TEXT("Could not read %s, so the owner of %s is unknown and nothing was written. %s"), *Marker, *BackupRoot, *Choose);
			return false;
		}
		TArray<FString> Lines;
		MarkerText.ParseIntoArrayLines(Lines);
		if (Lines.Num() < 2 || Lines[0].TrimStartAndEnd().IsEmpty() || Lines[1].TrimStartAndEnd().IsEmpty())
		{
			OutError = FString::Printf(TEXT("%s is empty or damaged, so the owner of %s is unknown and nothing was written. %s"), *Marker, *BackupRoot, *Choose);
			return false;
		}
		const FString MarkerJob = Lines[0].TrimStartAndEnd();
		const FString MarkerProject = Lines[1].TrimStartAndEnd();
		if (!MarkerJob.Equals(JobId, Case) || !MarkerProject.Equals(ProjectIdentity, Case))
		{
			OutError = FString::Printf(TEXT("%s belongs to job %s of project %s, so nothing was written or deleted. Choose another job id or backup directory."), *BackupRoot, *MarkerJob, *MarkerProject);
			return false;
		}
		return true;
	};
	// Half-written marker temp files from an older build that crashed while claiming the folder.
	auto DeleteStrayTemps = [&](const TArray<FString>& Entries)
	{
		for (const FString& Entry : Entries)
		{
			if (Entry.StartsWith(TempPrefix, Case))
			{
				FileManager.Delete(*(BackupRoot / Entry), false, true, true);
			}
		}
	};

	if (FileManager.DirectoryExists(*BackupRoot))
	{
		TArray<FString> Entries;
		FileManager.FindFiles(Entries, *(BackupRoot / TEXT("*")), true, true);
		bool bHasMarker = false;
		FString Foreign;
		for (const FString& Entry : Entries)
		{
			if (Entry.Equals(MarkerName, Case))
			{
				bHasMarker = true;
			}
			else if (!IsOsMetadataFilename(Entry) && !Entry.StartsWith(TempPrefix, Case) && Foreign.IsEmpty())
			{
				Foreign = Entry;
			}
		}
		if (bHasMarker)
		{
			if (!CheckMarker())
			{
				return false;
			}
			DeleteStrayTemps(Entries);
			return true;
		}
		if (!Foreign.IsEmpty() && bAdoptUnmarkedFolder)
		{
			// The caller knows this is the job's own half-written backup from a version that wrote no marker.
			UE_LOG(LogAssetMover, Display, TEXT("Claiming %s, the unfinished backup this job started before backup folders were marked."), *BackupRoot);
		}
		else if (!Foreign.IsEmpty())
		{
			// Even a folder laid out like a backup (Source, Replaced, ...) may be another project's only rollback copy: a backup made
			// by v0.1.0 has no marker and is never written into.
			OutError = FString::Printf(TEXT("%s already exists and is not an Asset Mover backup of this job (it contains %s and has no %s), so nothing was written or deleted. %s"),
				*BackupRoot, *Foreign, *MarkerName, *Choose);
			return false;
		}
		DeleteStrayTemps(Entries);
	}

	if (!FileManager.MakeDirectory(*BackupRoot, true) || HasLinkedPathComponent(BackupRoot, BackupRoot))
	{
		OutError = FString::Printf(TEXT("Could not create the backup folder %s."), *BackupRoot);
		return false;
	}
	bool bExisted = false;
	if (CreateFileExclusively(Marker, JobId + TEXT("\n") + ProjectIdentity + TEXT("\n"), bExisted))
	{
		return true;
	}
	if (bExisted)
	{
		// Another run claimed the folder first; it is ours only if that run was this job of this project.
		return CheckMarker();
	}
	OutError = FString::Printf(TEXT("Could not write %s, so nothing was written to the backup folder."), *Marker);
	return false;
}

bool AssetMover::ComputeSnapshotFolderHash(const FString& Directory, FString& OutHash)
{
	OutHash.Reset();
	TArray<FString> Found;
	if (!ListFilesWithoutLinks(Directory, Found))
	{
		return false;
	}
	FString Root = FPaths::ConvertRelativePathToFull(Directory);
	FPaths::NormalizeDirectoryName(Root);
	const FString Prefix = Root + TEXT("/");

	struct FHashedFile
	{
		FString Relative;
		FString Full;
	};
	TArray<FHashedFile> Entries;
	Entries.Reserve(Found.Num());
	for (const FString& File : Found)
	{
		FString Full = FPaths::ConvertRelativePathToFull(File);
		FPaths::NormalizeFilename(Full);
		if (Full.Len() <= Prefix.Len() || !Full.StartsWith(Prefix, ESearchCase::CaseSensitive))
		{
			return false;
		}
		FString Relative = Full.Mid(Prefix.Len());
		if (IsOsMetadataFilename(Relative))
		{
			continue;
		}
		FHashedFile& Entry = Entries.AddDefaulted_GetRef();
		Entry.Relative = MoveTemp(Relative);
		Entry.Full = MoveTemp(Full);
	}
	Entries.Sort([](const FHashedFile& A, const FHashedFile& B) { return FCString::Strcmp(*A.Relative, *B.Relative) < 0; });

	TArray<uint8> HashBuffer;
	HashBuffer.SetNumUninitialized(1024 * 1024); // an empty scratch buffer would make HashFile loop forever
	FString Listing;
	for (const FHashedFile& Entry : Entries)
	{
		const int64 Size = IFileManager::Get().FileSize(*Entry.Full);
		const FMD5Hash Hash = FMD5Hash::HashFile(*Entry.Full, &HashBuffer);
		if (Size < 0 || !Hash.IsValid())
		{
			return false;
		}
		Listing += FString::Printf(TEXT("%s|%lld|%s\n"), *Entry.Relative, Size, *LexToString(Hash).ToLower());
	}
	const FTCHARToUTF8 ListingUtf8(*Listing);
	OutHash = FMD5::HashBytes(reinterpret_cast<const uint8*>(ListingUtf8.Get()), static_cast<uint64>(ListingUtf8.Length()));
	return true;
}

bool AssetMover::VerifyMapSnapshotInventory(const FString& SnapshotDir, const FString& MarkerText, FString& OutError)
{
	IFileManager& FileManager = IFileManager::Get();
	const FString SnapshotMapDir = SnapshotDir / TEXT("MapFiles");
	auto ParseWholeNumber = [](const FString& Text, int64& OutNumber)
	{
		if (Text.IsEmpty() || Text.Len() > 18)
		{
			return false;
		}
		for (const TCHAR Digit : Text)
		{
			if (!FChar::IsDigit(Digit))
			{
				return false;
			}
		}
		OutNumber = FCString::Atoi64(*Text);
		return true;
	};
	auto IsMd5Hex = [](const FString& Text)
	{
		if (Text.Len() != 32)
		{
			return false;
		}
		for (const TCHAR Digit : Text)
		{
			if (!FChar::IsHexDigit(Digit))
			{
				return false;
			}
		}
		return true;
	};
	TArray<FString> MarkerLines;
	MarkerText.ParseIntoArrayLines(MarkerLines);
	TArray<uint8> HashBuffer;
	HashBuffer.SetNumUninitialized(1024 * 1024); // an empty scratch buffer would make HashFile loop forever
	for (const FString& Line : MarkerLines)
	{
		const bool bIsFile = Line.StartsWith(TEXT("file="));
		const bool bIsFolder = Line.StartsWith(TEXT("folder="));
		if (!bIsFile && !bIsFolder)
		{
			continue;
		}
		TArray<FString> Fields;
		Line.Mid(bIsFile ? 5 : 7).ParseIntoArray(Fields, TEXT("|"), false);
		int64 Expected = -1;
		int64 ExpectedBytes = -1;
		// file=<name>|<size>[|<md5>] (snapshots from before the hash have two fields);
		// folder=<name>|<files>[|<bytes>[|<aggregate md5>]] (see ComputeSnapshotFolderHash; older snapshots stop at the bytes).
		const bool bWellFormed = !Fields.IsEmpty() && !Fields[0].IsEmpty()
			&& (Fields.Num() == 2 || Fields.Num() == 3 || (!bIsFile && Fields.Num() == 4))
			&& ParseWholeNumber(Fields[1], Expected)
			&& (Fields.Num() < 3 || (bIsFile ? IsMd5Hex(Fields[2]) : ParseWholeNumber(Fields[2], ExpectedBytes)))
			&& (Fields.Num() < 4 || IsMd5Hex(Fields[3]));
		if (!bWellFormed)
		{
			OutError = FString::Printf(TEXT("The snapshot in %s is damaged (its marker has an unreadable line), so it was not restored and the live map files were left alone."), *SnapshotDir);
			return false;
		}
		const FString& Name = Fields[0];
		bool bIntact = false;
		if (bIsFile)
		{
			const FString SnapshotFile = SnapshotMapDir / Name;
			bIntact = FileManager.FileSize(*SnapshotFile) == Expected;
			if (bIntact && Fields.Num() == 3)
			{
				// A header damaged in place keeps the file's size; the hash catches it.
				const FMD5Hash Hash = FMD5Hash::HashFile(*SnapshotFile, &HashBuffer);
				bIntact = Hash.IsValid() && LexToString(Hash).Equals(Fields[2], ESearchCase::IgnoreCase);
			}
		}
		else
		{
			const FDirStats Stats = GetNonMetadataDirStats(SnapshotDir / Name);
			bIntact = FileManager.DirectoryExists(*(SnapshotDir / Name)) && Stats.Files == Expected && (ExpectedBytes < 0 || Stats.Bytes == ExpectedBytes);
			if (bIntact && Fields.Num() == 4)
			{
				// An actor or object package damaged in place keeps the folder's count and size; the aggregate hash catches it.
				FString FolderHash;
				bIntact = ComputeSnapshotFolderHash(SnapshotDir / Name, FolderHash) && FolderHash.Equals(Fields[3], ESearchCase::IgnoreCase);
			}
		}
		if (!bIntact)
		{
			OutError = FString::Printf(TEXT("The snapshot in %s is damaged (%s %s changed after it was taken), so it was not restored and the live map files were left alone."),
				*SnapshotDir, bIsFile ? TEXT("file") : TEXT("folder"), *Name);
			return false;
		}
	}
	return true;
}

FAssetMoverPipeline::FAssetMoverPipeline(const FAssetMoverJob& InJob, const FAssetMoverRunOptions& InOptions, IAssetMoverRunObserver* InObserver)
	: Job(InJob)
	, Observer(InObserver)
	, Options(InOptions)
{
	StageNames = Options.bRollback ? &AssetMover::Text::GetRollbackStageNames() : &AssetMover::Text::GetMoveStageNames();
}

bool FAssetMoverPipeline::PreparePaths(FString& OutError)
{
	const bool bOk = ValidateMove(Job.Source, Job.Destination, OutError)
		&& ContentPathToDirectory(Job.Source, SourceDir)
		&& ContentPathToDirectory(Job.Destination, DestinationDir)
		&& ContentPathToDirectory(GetExternalActorsPath(Job.Source), SourceActorsDir)
		&& ContentPathToDirectory(GetExternalObjectsPath(Job.Source), SourceObjectsDir)
		&& ContentPathToDirectory(GetExternalActorsPath(Job.Destination), DestinationActorsDir)
		&& ContentPathToDirectory(GetExternalObjectsPath(Job.Destination), DestinationObjectsDir);
	if (!bOk && OutError.IsEmpty())
	{
		OutError = TEXT("Could not map the content paths to folders on disk.");
	}
	return bOk;
}

void FAssetMoverPipeline::Pump()
{
	RefreshWorkerDiagnostics();
	if (Observer)
	{
		Observer->Tick();
	}
	WriteProgress(false);
}

void FAssetMoverPipeline::RefreshWorkerDiagnostics()
{
	// Worker threads (parallel map verification) write LiveWorkers; this runs on the game thread, which owns Progress.
	TArray<FAssetMoverWorkerDiagnostics> Workers;
	{
		FScopeLock Lock(&DiagnosticsMutex);
		for (const TPair<uint32, FAssetMoverWorkerDiagnostics>& Pair : LiveWorkers)
		{
			Workers.Add(Pair.Value);
		}
	}
	Workers.Sort([](const FAssetMoverWorkerDiagnostics& A, const FAssetMoverWorkerDiagnostics& B) { return A.Worker != B.Worker ? A.Worker < B.Worker : A.ProcessId < B.ProcessId; });
	const bool bHadWorkers = !Progress.Workers.IsEmpty();
	Progress.Workers = MoveTemp(Workers);
	const double Now = FPlatformTime::Seconds();
	if (Observer && (bHadWorkers || !Progress.Workers.IsEmpty()) && Now - LastDiagnosticsPush >= 0.5)
	{
		LastDiagnosticsPush = Now;
		Observer->OnProgress(Progress);
	}
}

void FAssetMoverPipeline::UpdateWorkerDiagnostics(const FAssetMoverWorkerDiagnostics& Diagnostics)
{
	FScopeLock Lock(&DiagnosticsMutex);
	LiveWorkers.Add(static_cast<uint32>(Diagnostics.ProcessId), Diagnostics);
}

void FAssetMoverPipeline::RemoveWorkerDiagnostics(uint32 ProcessId)
{
	FScopeLock Lock(&DiagnosticsMutex);
	LiveWorkers.Remove(ProcessId);
}

void FAssetMoverPipeline::SetProgress(int32 Done, int32 Total, const FString& Current, const FString& Message)
{
	Progress.Done = Done;
	Progress.Total = Total;
	Progress.Current = Current;
	Progress.Message = Message;

	float Before = 0.f;
	float All = 0.f;
	for (int32 Index = 0; Index < StageNames->Num(); ++Index)
	{
		const float Weight = GetStageWeight((*StageNames)[Index]);
		All += Weight;
		if (Index < Progress.StageIndex - 1)
		{
			Before += Weight;
		}
	}
	const float Fraction = Total > 0 ? FMath::Clamp(static_cast<float>(Done) / Total, 0.f, 1.f) : 0.f;
	Progress.Overall = All > 0.f ? FMath::Clamp((Before + GetStageWeight(Progress.Stage) * Fraction) / All, 0.f, 1.f) : 0.f;
	if (Observer)
	{
		Observer->OnProgress(Progress);
	}
	Pump();
}

void FAssetMoverPipeline::WriteProgress(bool bForce)
{
	const double Now = FPlatformTime::Seconds();
	if (JobDir.IsEmpty() || (!bForce && Now - LastProgressWrite < 0.5))
	{
		return;
	}
	LastProgressWrite = Now;
	Progress.UpdatedUtc = UtcNow();
	SaveJson(Progress, JobDir / TEXT("progress.json"));
}

bool FAssetMoverPipeline::ShouldStop(const FString& Before, FString& OutDetail)
{
	if (!Observer || !Observer->IsStopRequested())
	{
		return false;
	}
	bStopped = true;
	FailureStatus = TEXT("stopped");
	OutDetail = FString::Printf(TEXT("Stopped by request before %s. Resume to carry on from here."), *Before);
	return true;
}

bool FAssetMoverPipeline::RunBlocking(TFunction<bool()> Work)
{
	if (!Observer)
	{
		return Work();
	}
	TFuture<bool> Result = Async(EAsyncExecution::Thread, MoveTemp(Work));
	while (!Result.WaitFor(FTimespan::FromMilliseconds(30)))
	{
		Pump();
	}
	return Result.Get();
}

void FAssetMoverPipeline::NotifyReport()
{
	if (Observer)
	{
		Observer->OnReport(Report);
	}
}

int32 FAssetMoverPipeline::Run()
{
	Job.Source = NormalizeContentPath(Job.Source);
	Job.Destination = NormalizeContentPath(Job.Destination);
	if (Job.JobId.IsEmpty())
	{
		Job.JobId = MakeJobId();
	}
	if (!IsValidJobId(Job.JobId))
	{
		UE_LOG(LogAssetMover, Error, TEXT("Invalid job ID '%s'."), *Job.JobId);
		return 1;
	}
	if (Job.CreatedUtc.IsEmpty())
	{
		Job.CreatedUtc = UtcNow();
	}
	JobDir = GetJobDirectory(Job.JobId);
	IFileManager::Get().MakeDirectory(*(JobDir / TEXT("logs")), true);
	bInventoryLoaded = LoadJson(Inventory, JobDir / TEXT("inventory.json"));

	auto WaitForEditorAndRelaunch = [this]()
	{
		if (FollowUp != EAssetMoverFollowUp::None || !Job.bRelaunchEditor)
		{
			return;
		}
		if (Job.WaitForPid > 0 && Job.WaitForPid <= static_cast<int64>(MAX_uint32))
		{
			const uint32 EditorPid = static_cast<uint32>(Job.WaitForPid);
			const FString CancelPath = JobDir / FString::Printf(TEXT("launch-cancelled-%u"), FPlatformProcess::GetCurrentProcessId());
			const double WaitStart = FPlatformTime::Seconds();
			double ExitingSince = -1.0;
			bool bTerminated = false;
			while (FPlatformTime::Seconds() - WaitStart < 15.0 * 60.0)
			{
				if (IsEngineExitRequested() || FPaths::FileExists(CancelPath))
				{
					return;
				}
				const EProcessState State = GetProcessState(EditorPid);
				if (State == EProcessState::Gone)
				{
					break;
				}
				const double Elapsed = FPlatformTime::Seconds() - WaitStart;
				if (State == EProcessState::Exiting)
				{
					if (ExitingSince < 0.0)
					{
						ExitingSince = Elapsed;
					}
					else if (!bTerminated && Elapsed - ExitingSince >= ProcessExitGraceSeconds)
					{
						bTerminated = true;
						FProcHandle Editor = FPlatformProcess::OpenProcess(EditorPid);
						if (Editor.IsValid())
						{
							FPlatformProcess::TerminateProc(Editor);
							FPlatformProcess::CloseProc(Editor);
						}
#if PLATFORM_LINUX
						FPlatformProcess::Sleep(1.0f);
						if (GetProcessState(EditorPid) != EProcessState::Gone)
						{
							kill(static_cast<pid_t>(EditorPid), SIGKILL);
						}
#endif
					}
				}
				FPlatformProcess::Sleep(0.1f);
				Pump();
			}
		}
		RelaunchEditorIfRequested();
	};

	auto FailEarly = [this, &WaitForEditorAndRelaunch](const FString& Message) -> int32
	{
		UE_LOG(LogAssetMover, Error, TEXT("%s"), *Message);
		Report.Job = Job;
		Report.Status = TEXT("failed");
		Report.Errors.AddUnique(Message);
		ShowFinishedToObserver();
		WaitForEditorAndRelaunch();
		return 1;
	};

	if (IsJobProcessAlive(JobDir))
	{
		return FailEarly(FString::Printf(TEXT("Job %s is already running in another process."), *Job.JobId));
	}

	FAssetMoverReport Previous;
	const FString ReportPath = JobDir / TEXT("report.json");
	const bool bHaveReport = LoadJson(Previous, ReportPath);
	if (bHaveReport && (!Previous.Job.Source.Equals(Job.Source, ESearchCase::IgnoreCase)
		|| !Previous.Job.Destination.Equals(Job.Destination, ESearchCase::IgnoreCase) || Previous.Job.JobId != Job.JobId))
	{
		return FailEarly(FString::Printf(TEXT("Job ID %s already belongs to a different move."), *Job.JobId));
	}
	// Starting over would rebuild the backup from today's folders. After ClearDestination that would
	// discard the only copy of the previous pack. A cancelled launch with just job.json is still safe.
	if (!bHaveReport && DidJobRun(JobDir))
	{
		return FailEarly(FString::Printf(TEXT("The checkpoint %s is missing or unreadable. Restore it before resuming."), *ReportPath));
	}
	if (bHaveReport)
	{
		if (Previous.Status == TEXT("rolled_back"))
		{
			IFileManager::Get().Delete(*(JobDir / TEXT("restore-in-progress.txt")), false, true, true);
			Report = Previous;
			UE_LOG(LogAssetMover, Display, TEXT("Job %s has already been rolled back."), *Job.JobId);
			ShowFinishedToObserver();
			WaitForEditorAndRelaunch();
			return 0;
		}
		const bool bFinished = Previous.Status == StatusSucceeded || Previous.Status == StatusWithWarnings;
		if ((!Options.RetryPackages.IsEmpty() || Options.bRetryActors) && !bFinished)
		{
			return FailEarly(TEXT("Selecting retry packages or actors requires a completed move. Resume the unfinished job first."));
		}
		if (!Options.bRollback && FPaths::FileExists(JobDir / TEXT("rollback/started.txt")))
		{
			return FailEarly(FString::Printf(TEXT("Rollback already started for %s. Continue it with -Rollback."), *Job.JobId));
		}
		bool bRetryBlocked = false;
		const bool bSomethingToRetry = Options.bRetry && PrepareRetry(Previous, bRetryBlocked);
		if (bRetryBlocked)
		{
			return FailEarly(TEXT("Could not prepare retry because a previous map snapshot marker could not be invalidated. Remove the stale snapshot folder and try again."));
		}
		if (!Options.RetryPackages.IsEmpty() && !bSomethingToRetry)
		{
			return FailEarly(TEXT("None of the requested retry packages matched this job's inventory."));
		}
		if (Options.bRetryActors && !bSomethingToRetry)
		{
			return FailEarly(RetryFailureReason.IsEmpty() ? FString(TEXT("None of the requested actor files could be retried.")) : RetryFailureReason);
		}
		if (bFinished && !bSomethingToRetry && !Options.bRollback)
		{
			Report = Previous;
			UE_LOG(LogAssetMover, Display, TEXT("Job %s already finished (%s). Nothing to %s."), *Job.JobId, *Previous.Status, Options.bRetry ? TEXT("retry") : TEXT("do"));
			ShowFinishedToObserver();
			WaitForEditorAndRelaunch();
			return 0;
		}
		const int64 WaitForPid = Job.WaitForPid;
		const bool bRelaunch = Job.bRelaunchEditor;
		Job = Previous.Job;
		Job.WaitForPid = WaitForPid;
		Job.bRelaunchEditor = bRelaunch;
		Report = Previous;
		Report.Job = Job;
		if (!Options.bRollback)
		{
			// Preserve switches recorded when the job was created unless the caller explicitly overrode them.
			ApplySavedOptionsFromJob(Job, Options);
			SaveOptionsToJob(Options, Job);
			Report.Job = Job;
		}
		// Kept before this run's first save refreshes UpdatedUtc (see LegacyUpdatedUtc).
		if (Report.LegacyUpdatedUtc.IsEmpty() && !Report.bLegacyUpdatedUnknown)
		{
			Report.LegacyUpdatedUtc = Previous.UpdatedUtc;
			Report.bLegacyUpdatedUnknown = Previous.UpdatedUtc.IsEmpty();
		}
		// Only stamp a legacy report with this project when its backup (if any) lives inside this project's own directory.
		if (Report.ProjectFile.IsEmpty() && (Report.BackupDir.IsEmpty() || IsPathUnderCurrentProjectDir(Report.BackupDir)))
		{
			Report.ProjectFile = GetProjectFileFull();
		}
		const FString BeforeRollbackPath = JobDir / TEXT("rollback-before.json");
		if (Options.bRollback)
		{
			// Saved back if the rollback is refused before it changes anything, errors and all (BuildReportAfterRefusedRollback).
			// Also kept on disk until this run ends: this run saves its "running" state first, so if the process ends during the
			// checks, the next rollback attempt still has the move's own report. A file left by such an attempt is the one to use.
			const bool bRollbackStarted = FPaths::FileExists(JobDir / TEXT("rollback/started.txt"));
			FAssetMoverReport Earlier;
			if (!bRollbackStarted && LoadJson(Earlier, BeforeRollbackPath) && Earlier.Job.JobId == Job.JobId && !Earlier.Status.IsEmpty())
			{
				ReportBeforeRollback = Earlier;
			}
			else
			{
				ReportBeforeRollback = Report;
				if (!bRollbackStarted)
				{
					SaveJson(ReportBeforeRollback, BeforeRollbackPath);
				}
			}
			bHasReportBeforeRollback = true;
		}
		else
		{
			// A resumed move or retry is the job's state from now on.
			IFileManager::Get().Delete(*BeforeRollbackPath, false, true, true);
		}
		Report.Errors.Reset();
		// A Backup stage without times (v0.1.0) that started but did not finish wrote into its folder without an owner marker. Kept in
		// the report so StageBackup can still claim that folder after a later attempt has stamped the stage.
		if (const FAssetMoverStage* BackupStage = Report.Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("Backup"); }))
		{
			if (BackupStage->StartedUtc.IsEmpty() && BackupStage->FinishedUtc.IsEmpty() && BackupStage->Status != TEXT("done") && !StageNeverStarted(*BackupStage))
			{
				Report.bLegacyBackupInterrupted = true;
			}
		}
		if (!Options.bRollback)
		{
			// A refused rollback's reasons describe that attempt; a resumed move or retry judges its own result.
			Report.Warnings.RemoveAll([](const FString& Warning) { return Warning.StartsWith(RefusedRollbackWarningPrefix); });
			Report.UnshownRollbackRefusal.Reset();
		}
		Report.bReported = false;
		UE_LOG(LogAssetMover, Display, TEXT("Resuming job %s after its last finished stage."), *Job.JobId);
	}
	else if (Options.bRetry || Options.bRollback)
	{
		return FailEarly(FString::Printf(TEXT("Recovery requires an earlier job, but %s has no matching report."), *(JobDir / TEXT("report.json"))));
	}
	else
	{
		Report = FAssetMoverReport();
		SaveOptionsToJob(Options, Job);
		Report.Job = Job;
		Report.ProjectFile = GetProjectFileFull();
		Report.StartedUtc = UtcNow();
	}
	// This version marks the Move's first change (move-started.txt); a Move an older version started keeps "unknown".
	{
		const FAssetMoverStage* MoveStage = Report.Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("Move"); });
		if (!MoveStage || StageNeverStarted(*MoveStage))
		{
			Report.bTracksMoveStart = true;
		}
	}
	Report.bActorIdentityRequested |= Options.bVerifyActorIdentity;
	Report.Status = TEXT("running");
	Progress = FAssetMoverProgress();
	Progress.JobId = Job.JobId;
	Progress.Operation = Options.bRollback ? TEXT("rollback") : TEXT("move");
	Progress.StageCount = StageNames->Num();
	Progress.ProcessId = static_cast<int64>(FPlatformProcess::GetCurrentProcessId());
	Progress.Status = TEXT("running");
	if (!SaveJson(Job, JobDir / TEXT("job.json")) || !SaveReport())
	{
		return FailEarly(FString::Printf(TEXT("Could not write the job state in %s, so nothing was changed. Is the folder read-only or the disk full?"), *JobDir));
	}

	UE_LOG(LogAssetMover, Display, TEXT("Asset Mover job %s: %s -> %s"), *Job.JobId, *Job.Source, *Job.Destination);

	WriteProgress(true);
	NotifyReport();

	FString Error;
	if (!PreparePaths(Error))
	{
		Report.Errors.Add(Error);
		Finish(TEXT("blocked"));
		return 1;
	}
	// Recorded for other jobs' rollback ordering, which can no longer resolve these paths once their mount and plugin are gone.
	{
		const FString SourceDiskNow = CanonicalProjectPath(SourceDir);
		const FString DestinationDiskNow = CanonicalProjectPath(DestinationDir);
		// Once this job may have changed files, its folders are where it changed them. A plugin or folder link pointed elsewhere since
		// would make a resume or rollback work on another copy of the content (a rollback would install this job's backup over it).
		const FAssetMoverStage* MoveStage = Report.Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("Move"); });
		const bool bMayHaveChanged = Options.bRollback || (MoveStage && !StageNeverStarted(*MoveStage)) || HasClearedDestination(JobDir, Report);
		FString Moved;
		if (bMayHaveChanged && !IsSameJobFolder(Report.SourceDiskDir, SourceDiskNow))
		{
			Moved = FString::Printf(TEXT("%s now resolves to %s, but this job ran in %s"), *Job.Source, *SourceDiskNow, *Report.SourceDiskDir);
		}
		else if (bMayHaveChanged && !IsSameJobFolder(Report.DestinationDiskDir, DestinationDiskNow))
		{
			Moved = FString::Printf(TEXT("%s now resolves to %s, but this job ran in %s"), *Job.Destination, *DestinationDiskNow, *Report.DestinationDiskDir);
		}
		if (!Moved.IsEmpty())
		{
			Report.Errors.Add(Moved + TEXT(" (was a plugin or folder link pointed elsewhere?). Nothing was changed. Point it back to continue this job."));
			Finish(TEXT("blocked"));
			return 1;
		}
		Report.SourceDiskDir = SourceDiskNow;
		Report.DestinationDiskDir = DestinationDiskNow;
	}

	FailureStatus = TEXT("blocked");
	if (!RunStage(TEXT("WaitForEditor"), &FAssetMoverPipeline::StageWaitForEditor, true))
	{
		Finish(FailureStatus);
		return 1;
	}
	if (Options.bRollback)
	{
		const bool bOk = RunStage(TEXT("Rollback"), &FAssetMoverPipeline::StageRollback, false);
		const bool bFinished = Finish(bOk ? TEXT("rolled_back") : (bStopped ? TEXT("stopped") : TEXT("failed")));
		return bFinished && bOk ? 0 : 1;
	}
	if (!RunStage(TEXT("Preflight"), &FAssetMoverPipeline::StagePreflight, true))
	{
		Finish(FailureStatus);
		return 1;
	}
	if (Job.bDryRun)
	{
		return Finish(TEXT("dry_run")) ? 0 : 1;
	}

	FailureStatus = TEXT("failed");
	const TPair<const TCHAR*, FStageBody> Stages[] =
	{
		{ TEXT("Backup"), &FAssetMoverPipeline::StageBackup },
		{ TEXT("ClearDestination"), &FAssetMoverPipeline::StageClearDestination },
		{ TEXT("Move"), &FAssetMoverPipeline::StageMove },
		{ TEXT("Redirect"), &FAssetMoverPipeline::StageRedirect },
		{ TEXT("ResaveAssets"), &FAssetMoverPipeline::StageResaveAssets },
		{ TEXT("RehomeActors"), &FAssetMoverPipeline::StageRehomeActors },
		{ TEXT("ResaveMaps"), &FAssetMoverPipeline::StageResaveMaps },
		{ TEXT("Verify"), &FAssetMoverPipeline::StageVerify },
	};
	for (const TPair<const TCHAR*, FStageBody>& Stage : Stages)
	{
		// Redirect always runs to revalidate live DefaultEngine.ini redirects on resume (it is a fast no-op when already present).
		const bool bAlwaysRunStage = FCString::Strcmp(Stage.Key, TEXT("Redirect")) == 0;
		if (!RunStage(Stage.Key, Stage.Value, bAlwaysRunStage))
		{
			Finish(FailureStatus);
			return 1;
		}
	}

	const bool bWarnings = Report.Warnings.Num() > 0 || Report.PackagesNotResaved.Num() > 0 || Report.ActorFilesNotRehomed.Num() > 0
		|| Report.VerifyProblems.Num() > 0 || Report.CrashedPackages.Num() > 0 || Report.VerifyCrashedPackages.Num() > 0;
	return Finish(bWarnings ? StatusWithWarnings : StatusSucceeded) ? 0 : 1;
}

bool FAssetMoverPipeline::RunStage(const FString& Name, FStageBody Body, bool bAlwaysRun)
{
	auto FindStage = [this, &Name]()
	{
		return Report.Stages.FindByPredicate([&Name](const FAssetMoverStage& Stage) { return Stage.Name == Name; });
	};

	FAssetMoverStage* Stage = FindStage();
	if (!Stage)
	{
		FAssetMoverStage NewStage;
		NewStage.Name = Name;
		NewStage.Status = TEXT("pending");
		Report.Stages.Add(NewStage);
		Stage = FindStage();
	}

	Progress.Stage = Name;
	Progress.StageLabel = AssetMover::Text::GetStageLabel(Name);
	Progress.StageIndex = StageNames->IndexOfByKey(Name) + 1;
	if (!bAlwaysRun && (Stage->Status == TEXT("done") || Stage->Status == TEXT("skipped")))
	{
		UE_LOG(LogAssetMover, Display, TEXT("[%s] already %s in an earlier run."), *Name, *Stage->Status);
		return true;
	}

	FString StopDetail;
	// A stop must not land between steps that only make sense together: after ClearDestination removed the old pack the new one
	// has to be published, and once the pack has moved its redirects have to be installed.
	// The marker covers a clear in progress; a report resumed from before the marker existed counts a finished clear instead.
	// A clear that crashed part way has to finish too (the stage is resumed while the marker is there).
	bool bClearedLive = !JobDir.IsEmpty() && HasClearedDestination(JobDir, Report);
	// A v0.1.0 clear (no marker, no stage times) counts as possibly begun. When every file its backup copied from the destination is
	// still there unchanged, it deleted nothing, so a stop may land again and a later refusal really changed nothing.
	if (bClearedLive && (Name == TEXT("ClearDestination") || Name == TEXT("Move")) && IsLegacyClearUntouched())
	{
		bClearedLive = false;
	}
	const bool bFinishingReplacement = bClearedLive && (Name == TEXT("Move") || Name == TEXT("ClearDestination"));
	const bool bStopAllowed = Name != TEXT("WaitForEditor") && Name != TEXT("Redirect") && !bFinishingReplacement;
	if (bStopAllowed && ShouldStop(FString::Printf(TEXT("\"%s\""), *Progress.StageLabel), StopDetail))
	{
		// Only a stage known not to have begun is marked as stopped before it began (StageNeverStarted reads that Detail).
		// An earlier "done", a recorded failure, a crashed "running" and a "stopped" stage without that Detail (it may have
		// run, for example a v0.1.0 report or a stage stopped part way) keep their state.
		if (Stage->Status == TEXT("pending") || (Stage->Status == TEXT("stopped") && Stage->Detail == StoppedBeforeStartDetail))
		{
			Stage->Status = TEXT("stopped");
			Stage->Detail = StoppedBeforeStartDetail;
		}
		SaveReport();
		NotifyReport();
		UE_LOG(LogAssetMover, Display, TEXT("[%s] not started: %s"), *Name, *StopDetail);
		return false;
	}

	// A report without stage times (v0.1.0) is read as "may have deleted" only while the clear has no StartedUtc. Stamping
	// StartedUtc below would turn that into "refused before deleting" if this attempt refuses before it writes the marker, so
	// record what the old report says in the marker first.
	if (Name == TEXT("ClearDestination") && bClearedLive && !FPaths::FileExists(JobDir / TEXT("clear-started.txt"))
		&& !WriteTextAtomically(JobDir / TEXT("clear-started.txt"), Job.JobId))
	{
		Stage->Status = TEXT("failed");
		Report.Errors.AddUnique(FString::Printf(TEXT("Could not write %s, so the %s stage did not start."), *(JobDir / TEXT("clear-started.txt")), *Name));
		UE_LOG(LogAssetMover, Error, TEXT("[%s] not started: the clear-started marker could not be written."), *Name);
		return false;
	}

	// Ordering between jobs reads when each stage last started and finished, so a resumed stage must not keep the finish
	// time of an earlier attempt.
	const FString PreviousStatus = Stage->Status;
	const FString PreviousDetail = Stage->Detail;
	const FString PreviousStartedUtc = Stage->StartedUtc;
	const FString PreviousFinishedUtc = Stage->FinishedUtc;
	Stage->Status = TEXT("running");
	Stage->StartedUtc = UtcNow();
	Stage->FinishedUtc.Reset();
	if (Stage->Detail == StoppedBeforeStartDetail)
	{
		Stage->Detail.Reset();
	}
	if (!SaveReport())
	{
		// Without a written state a crash in this stage could not be resumed safely. The body did not run, so the stage keeps
		// the state of the last attempt that did: marking it "failed" without StartedUtc would read as a v0.1.0 stage that ran
		// (HasClearedDestination, StageNeverStarted). The job still fails through Report.Errors.
		Stage->Status = PreviousStatus;
		Stage->Detail = PreviousDetail;
		Stage->StartedUtc = PreviousStartedUtc;
		Stage->FinishedUtc = PreviousFinishedUtc;
		Report.Errors.AddUnique(FString::Printf(TEXT("Could not write %s, so the %s stage did not start."), *(JobDir / TEXT("report.json")), *Name));
		UE_LOG(LogAssetMover, Error, TEXT("[%s] not started: the job state could not be written."), *Name);
		return false;
	}
	UE_LOG(LogAssetMover, Display, TEXT("[%s] started"), *Name);
	NotifyReport();
	SetProgress(0, 0, FString(), Progress.StageLabel);

	FString Detail;
	bool bSkipped = false;
	WorkerMessage.Reset();
	const bool bOk = (this->*Body)(Detail, bSkipped);

	Stage = FindStage();
	Stage->Status = bOk ? (bSkipped ? TEXT("skipped") : TEXT("done")) : (bStopped ? TEXT("stopped") : TEXT("failed"));
	Stage->Detail = Detail;
	Stage->FinishedUtc = UtcNow();
	if (!bOk && !bStopped && !Detail.IsEmpty())
	{
		Report.Errors.AddUnique(Detail);
	}
	if (!SaveReport())
	{
		Report.Errors.AddUnique(FString::Printf(TEXT("Could not commit the %s checkpoint."), *Name));
		NotifyReport();
		return false;
	}
	NotifyReport();

	if (bOk || bStopped)
	{
		UE_LOG(LogAssetMover, Display, TEXT("[%s] %s: %s"), *Name, *Stage->Status, *Detail);
	}
	else
	{
		UE_LOG(LogAssetMover, Error, TEXT("[%s] failed: %s"), *Name, *Detail);
	}
	return bOk;
}

bool FAssetMoverPipeline::IsStageDone(const FString& Name) const
{
	const FAssetMoverStage* Stage = Report.Stages.FindByPredicate([&Name](const FAssetMoverStage& Item) { return Item.Name == Name; });
	return Stage && (Stage->Status == TEXT("done") || Stage->Status == TEXT("skipped"));
}

bool FAssetMoverPipeline::PrepareRetry(FAssetMoverReport& Previous, bool& bOutBlocked) const
{
	bOutBlocked = false;
	auto SetPending = [&Previous](const TCHAR* Name)
	{
		if (FAssetMoverStage* Stage = Previous.Stages.FindByPredicate([Name](const FAssetMoverStage& Item) { return Item.Name == Name; }))
		{
			Stage->Status = TEXT("pending");
			Stage->Detail.Reset();
			Stage->StartedUtc.Reset();
			Stage->FinishedUtc.Reset();
		}
	};
	auto IsDone = [&Previous](const TCHAR* Name)
	{
		const FAssetMoverStage* Stage = Previous.Stages.FindByPredicate([Name](const FAssetMoverStage& Item) { return Item.Name == Name; });
		return Stage && Stage->Status == TEXT("done");
	};

	TArray<FString> Retrying;
	RetryFailureReason.Reset();
	const bool bActorSelection = Options.bRetryActors;
	const bool bSelective = bActorSelection || !Options.RetryPackages.IsEmpty();
	Previous.RetryPackages.Reset();
	Previous.RetryActorMap.Reset();
	Previous.RetryActorPackages.Reset();
	TArray<FString> RequestedPackages = Options.RetryPackages;
	FAssetMoverActorRetrySelection ActorSelection;
	if (bActorSelection)
	{
		TArray<FString> DestinationMaps;
		for (const FAssetMoverPackage& Package : Inventory.Packages)
		{
			if (Package.bIsMap)
			{
				DestinationMaps.Add(RemapPackageName(Package.PackageName, Job.Source, Job.Destination));
			}
		}
		if (!Retry::ValidateSelection(Previous, Options.RetryActorsMap, Options.RetryActors, DestinationMaps,
				[](const FString& Actor) { return FPackageName::DoesPackageExist(Actor); }, ActorSelection, RetryFailureReason))
		{
			UE_LOG(LogAssetMover, Error, TEXT("%s"), *RetryFailureReason);
			return false;
		}
		// Written before anything runs, so an interrupted retry resumes the same selection and the choice stays on record.
		ActorSelection.CreatedUtc = UtcNow();
		if (!SaveJson(ActorSelection, GetJobDirectory(Job.JobId) / TEXT("retry-selection.json")))
		{
			RetryFailureReason = FString::Printf(TEXT("Could not save the retry selection in %s, so nothing was changed."), *GetJobDirectory(Job.JobId));
			return false;
		}
		Previous.RetryActorMap = ActorSelection.MapPackage;
		Previous.RetryActorPackages = ActorSelection.ActorPackages;
		RequestedPackages = { ActorSelection.MapPackage };
	}
	auto IsSelectedActor = [&ActorSelection, bActorSelection](const FString& Package)
	{
		if (!bActorSelection)
		{
			return false;
		}
		return ActorSelection.ActorPackages.IsEmpty() ? IsUnderContentPath(Package, GetExternalActorsPath(ActorSelection.MapPackage))
			: ActorSelection.ActorPackages.ContainsByPredicate([&Package](const FString& Actor) { return Actor.Equals(Package, ESearchCase::IgnoreCase); });
	};
	bool bRetryAssets = !bSelective && !Previous.PackagesNotResaved.IsEmpty();
	bool bRetryVerification = !bSelective && !Previous.VerifyProblems.IsEmpty();
	for (const FString& Requested : RequestedPackages)
	{
		const FString Normalized = NormalizeContentPath(Requested);
		const FAssetMoverPackage* Match = Inventory.Packages.FindByPredicate([&](const FAssetMoverPackage& Package)
		{
			return Package.PackageName.Equals(Normalized, ESearchCase::IgnoreCase)
				|| RemapPackageName(Package.PackageName, Job.Source, Job.Destination).Equals(Normalized, ESearchCase::IgnoreCase);
		});
		if (!Match)
		{
			UE_LOG(LogAssetMover, Error, TEXT("%s is not a package or map in this job's inventory."), *Normalized);
			return false;
		}
		Previous.RetryPackages.AddUnique(RemapPackageName(Match->PackageName, Job.Source, Job.Destination));
		bRetryAssets |= !Match->bIsMap;
	}
	bool bRetryActors = IsDone(TEXT("RehomeActors")) && !Previous.ActorFilesNotRehomed.IsEmpty();
	const FString ActorRoot = GetExternalActorsPath(Job.Destination);
	Previous.CrashedPackages.RemoveAll([&](const FString& Package)
	{
		if (bSelective && !Previous.RetryPackages.Contains(Package) && !IsSelectedActor(Package))
		{
			return false;
		}
		bRetryVerification = true;
		if (IsUnderContentPath(Package, ActorRoot))
		{
			bRetryActors = true;
		}
		else if (Inventory.Packages.ContainsByPredicate([&](const FAssetMoverPackage& Item)
			{ return !Item.bIsMap && RemapPackageName(Item.PackageName, Job.Source, Job.Destination) == Package; }))
		{
			bRetryAssets = true;
			Previous.PackagesNotResaved.AddUnique(Package + TEXT(" (a worker crashed on it)"));
		}
		Previous.Warnings.RemoveAll([&Package](const FString& Warning) { return Warning.StartsWith(Package + TEXT(" crashed ")); });
		return true;
	});
	Previous.VerifyCrashedPackages.RemoveAll([&](const FString& Package)
	{
		if (bSelective && !Previous.RetryPackages.Contains(Package))
		{
			return false;
		}
		bRetryVerification = true;
		Previous.Warnings.RemoveAll([&Package](const FString& Warning) { return Warning.StartsWith(Package + TEXT(" crashed ")); });
		return true;
	});
	if (bRetryAssets)
	{
		SetPending(TEXT("ResaveAssets"));
		Retrying.Add(TEXT("ResaveAssets"));
	}

	// Actor files usually fail to rewrite because something they need was missing, such as a plugin that was off. Every
	// map's actor files are loaded and saved again; the ones that were rewritten before come out the same.
	if (!bSelective && bRetryActors)
	{
		SetPending(TEXT("RehomeActors"));
		Retrying.Add(FString::Printf(TEXT("RehomeActors (%d actor files were not rewritten)"), Previous.ActorFilesNotRehomed.Num()));
	}

	if (bActorSelection)
	{
		SetPending(TEXT("RehomeActors"));
		Retrying.Add(ActorSelection.ActorPackages.IsEmpty()
			? FString::Printf(TEXT("RehomeActors (every actor file of %s)"), *ActorSelection.MapPackage)
			: FString::Printf(TEXT("RehomeActors (%d selected actor files of %s)"), ActorSelection.ActorPackages.Num(), *ActorSelection.MapPackage));
	}

	// Maps put back after their resave are resaved again from the state they were put back to; resaved maps stay.
	// Validate snapshot marker invalidation BEFORE modifying Previous.Maps so a failed invalidation aborts the retry safely.
	for (const FAssetMoverMapResult& Result : Previous.Maps)
	{
		const bool bAgain = bSelective ? Previous.RetryPackages.Contains(Result.PackageName) : Result.bRestored;
		if (!bAgain)
		{
			continue;
		}
		const FString SnapshotDir = GetMapSnapshotDir(Result.PackageName);
		const FString CompleteMarker = SnapshotDir / TEXT("complete.txt");
		const FString CommittedMarker = SnapshotDir / TEXT("committed.txt");
		if (FPaths::FileExists(CompleteMarker) && !FPaths::FileExists(CommittedMarker))
		{
			// A snapshot folder reached through a link may belong to another job; its markers are not ours to change.
			if (HasLinkedPathComponent(SnapshotDir, GetJobDirectory(Job.JobId) / TEXT("snapshots")))
			{
				UE_LOG(LogAssetMover, Error, TEXT("Cannot retry %s: the snapshot folder %s is a symbolic link or reparse point."), *Result.PackageName, *SnapshotDir);
				bOutBlocked = true;
				return false;
			}
			const bool bMarkedCommitted = WriteTextAtomically(CommittedMarker, Result.PackageName);
			const bool bDeletedComplete = IFileManager::Get().Delete(*CompleteMarker, false, true, true);
			if (!bMarkedCommitted && !bDeletedComplete)
			{
				UE_LOG(LogAssetMover, Error, TEXT("Cannot retry %s: could not invalidate stale snapshot marker in %s."), *Result.PackageName, *SnapshotDir);
				bOutBlocked = true;
				return false;
			}
		}
	}
	TArray<FString> RestoredMaps;
	Previous.Maps.RemoveAll([&](const FAssetMoverMapResult& Result)
	{
		const bool bAgain = bSelective ? Previous.RetryPackages.Contains(Result.PackageName) : Result.bRestored;
		if (bAgain)
		{
			RestoredMaps.Add(Result.PackageName);
		}
		return bAgain;
	});
	const bool bSelectsMaps = bSelective && Inventory.Packages.ContainsByPredicate([&](const FAssetMoverPackage& Package)
	{
		return Package.bIsMap && Previous.RetryPackages.Contains(RemapPackageName(Package.PackageName, Job.Source, Job.Destination));
	});
	if (!RestoredMaps.IsEmpty() || bSelectsMaps)
	{
		Previous.Warnings.RemoveAll([&RestoredMaps](const FString& Warning)
		{
			return RestoredMaps.ContainsByPredicate([&Warning](const FString& MapName)
			{
				return Warning.StartsWith(FString::Printf(TEXT("The resave of %s "), *MapName));
			});
		});
		SetPending(TEXT("ResaveMaps"));
		Retrying.Add(bSelective ? TEXT("ResaveMaps (selected maps)") : FString::Printf(TEXT("ResaveMaps (%d maps were put back)"), RestoredMaps.Num()));
	}

	if (Retrying.IsEmpty() && !bRetryVerification)
	{
		return false;
	}
	SetPending(TEXT("Verify"));
	UE_LOG(LogAssetMover, Display, TEXT("Retrying %s."), Retrying.IsEmpty()
		? TEXT("Verify") : *(FString::Join(Retrying, TEXT(" and ")) + TEXT(", then Verify")));
	return true;
}

bool FAssetMoverPipeline::StageWaitForEditor(FString& OutDetail, bool& bOutSkipped)
{
	if (Job.WaitForPid <= 0 || Job.WaitForPid > static_cast<int64>(MAX_uint32))
	{
		bOutSkipped = true;
		OutDetail = TEXT("No editor to wait for.");
		return true;
	}

	const uint32 ProcessId = static_cast<uint32>(Job.WaitForPid);
	const FString CancelPath = JobDir / FString::Printf(TEXT("launch-cancelled-%u"), FPlatformProcess::GetCurrentProcessId());
	auto CheckCancelled = [this, &CancelPath, &OutDetail]() -> bool
	{
		if (IsEngineExitRequested() || FPaths::FileExists(CancelPath))
		{
			bStopped = true;
			FailureStatus = TEXT("stopped");
			OutDetail = TEXT("Cancelled from the editor before the move started.");
			return true;
		}
		return ShouldStop(TEXT("starting the move"), OutDetail);
	};

	const double Start = FPlatformTime::Seconds();
	double LastLog = -10.0;
	double ExitingSince = -1.0;
	bool bEndedExitingEditor = false;
	for (;;)
	{
		if (CheckCancelled())
		{
			return false;
		}
		int32 EditorExitCode = 0;
		const EProcessState State = GetProcessState(ProcessId, &EditorExitCode);
		if (State == EProcessState::Gone)
		{
			break;
		}
		const double Elapsed = FPlatformTime::Seconds() - Start;
		if (State == EProcessState::Exiting)
		{
			if (ExitingSince < 0.0)
			{
				ExitingSince = Elapsed;
			}
			else if (!bEndedExitingEditor && Elapsed - ExitingSince >= ProcessExitGraceSeconds)
			{
				bEndedExitingEditor = true;
				// The editor has closed (it set its exit code) but its process never ended. End what is left of it, so
				// nothing it still holds open can block the move, then keep waiting until it is actually gone.
				FProcHandle Editor = FPlatformProcess::OpenProcess(ProcessId);
				if (Editor.IsValid())
				{
					FPlatformProcess::TerminateProc(Editor);
					FPlatformProcess::CloseProc(Editor);
				}
#if PLATFORM_LINUX
				FPlatformProcess::Sleep(1.0f);
				if (GetProcessState(ProcessId) != EProcessState::Gone)
				{
					kill(static_cast<pid_t>(ProcessId), SIGKILL);
				}
#endif
				UE_LOG(LogAssetMover, Warning, TEXT("The editor (process %u) closed with exit code %d but its process had not ended %.0f s later; ended it."),
					ProcessId, EditorExitCode, ProcessExitGraceSeconds);
			}
		}
		if (Elapsed > 15.0 * 60.0)
		{
			OutDetail = FString::Printf(TEXT("The editor (process %u) did not close within 15 minutes. Close it and run the job again."), ProcessId);
			return false;
		}
		if (Elapsed - LastLog >= 10.0)
		{
			UE_LOG(LogAssetMover, Display, TEXT("Waiting for the editor (process %u) to close..."), ProcessId);
			LastLog = Elapsed;
			SetProgress(0, 0, FString(), TEXT("Waiting for the editor to save your work and close"));
		}
		for (int32 Step = 0; Step < 20; ++Step)
		{
			if (CheckCancelled())
			{
				return false;
			}
			FPlatformProcess::Sleep(0.05f);
			Pump();
		}
	}
	for (int32 Step = 0; Step < 40; ++Step)
	{
		if (CheckCancelled())
		{
			return false;
		}
		FPlatformProcess::Sleep(0.05f);
		Pump();
	}
	OutDetail = bEndedExitingEditor
		? FString::Printf(TEXT("Editor process %u closed (it did not end by itself, so it was ended)."), ProcessId)
		: FString::Printf(TEXT("Editor process %u closed."), ProcessId);
	return true;
}

bool FAssetMoverPipeline::StagePreflight(FString& OutDetail, bool& bOutSkipped)
{
	TArray<FString> Problems;
	IFileManager& FileManager = IFileManager::Get();

	TArray<uint32> ExitingEditors;
	FString ActiveChildInfo;
	const bool bCleanupStaleChildren = !Job.bDryRun;
	if (HasAnyRunningJobChild(&ActiveChildInfo, bCleanupStaleChildren))
	{
		Problems.Add(FString::Printf(TEXT("An Asset Mover worker is still running (%s). Wait for it to finish or end it before continuing."), *ActiveChildInfo));
	}
	else if (IsAnyEditorRunning(&ExitingEditors, Options.bIgnoreRunningEditors, 0, bCleanupStaleChildren))
	{
		Problems.Add(TEXT("An Unreal editor or commandlet is still running. Close it and let workers finish."));
	}
	for (const uint32 ProcessId : ExitingEditors)
	{
		UE_LOG(LogAssetMover, Warning, TEXT("UnrealEditor.exe process %u has closed but its process has not ended. It does not count as a running editor; if a step fails on a locked file, end it and run the job again."), ProcessId);
	}

	if (const IConsoleVariable* Relocation = IConsoleManager::Get().FindConsoleVariable(TEXT("Package.Relocation")))
	{
		if (Relocation->GetInt() != 0)
		{
			Problems.Add(TEXT("Package.Relocation is on. It rewrites unrelated references relative to the move; set it to 0 first."));
		}
	}

	const TPair<FString, FString> MountChecks[] =
	{
		{ Job.Source, SourceDir },
		{ GetExternalActorsPath(Job.Source), SourceActorsDir },
		{ GetExternalObjectsPath(Job.Source), SourceObjectsDir },
		{ Job.Destination, DestinationDir },
		{ GetExternalActorsPath(Job.Destination), DestinationActorsDir },
		{ GetExternalObjectsPath(Job.Destination), DestinationObjectsDir },
	};
	// Check all six trees before any registry scan or size estimate, even on resume with a cached inventory.
	const bool bSourceExists = FileManager.DirectoryExists(*SourceDir);
	const FString& InventoryRoot = bSourceExists ? SourceDir : DestinationDir;
	TArray<FString> InventoryFiles;
	// Every listing is kept for the portability, write-access and disk-space checks below (original file system spellings).
	TMap<FString, TArray<FString>> ListedFiles;
	for (const TPair<FString, FString>& Check : MountChecks)
	{
		FString MountError;
		TArray<FString> Files;
		if (!IsDirectoryInsideMountContent(Check.Key, Check.Value, MountError)
			|| (FileManager.DirectoryExists(*Check.Value) && !ListFilesWithoutLinks(Check.Value, Files, &MountError)))
		{
			Problems.Add(MountError);
		}
		else
		{
			if (Check.Value.Equals(InventoryRoot, ESearchCase::CaseSensitive))
			{
				InventoryFiles = Files;
			}
			ListedFiles.Add(Check.Value, MoveTemp(Files));
		}
	}
	for (const FString& DestinationPath : { DestinationDir, DestinationActorsDir, DestinationObjectsDir })
	{
		if (FileManager.FileExists(*DestinationPath))
		{
			Problems.Add(FString::Printf(TEXT("%s is a file, not a folder."), *DestinationPath));
		}
	}
	const TPair<FString, FString> OverlapChecks[] =
	{
		{ SourceDir, DestinationDir },
		{ SourceActorsDir, DestinationActorsDir },
		{ SourceObjectsDir, DestinationObjectsDir },
	};
	for (const TPair<FString, FString>& Overlap : OverlapChecks)
	{
		if (ArePathsCanonicallyOverlapping(Overlap.Key, Overlap.Value))
		{
			Problems.Add(FString::Printf(TEXT("Source %s and destination %s resolve to the same or overlapping folders on disk."), *Overlap.Key, *Overlap.Value));
		}
	}

	// Names a copy to the other platform could not keep, and paths too long to back up or snapshot (before any FName folds case).
	if (bSourceExists && !IsStageDone(TEXT("Move")) && Problems.IsEmpty())
	{
		CheckPortability(ListedFiles, Problems);
	}

	// A Move stage that started but did not finish may have moved some of its folders; StageMove finishes the rest.
	const FAssetMoverStage* MoveStage = Report.Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("Move"); });
	const bool bMoved = IsStageDone(TEXT("Move"));
	// A Move stopped before it began moved nothing, so the source must still be there. A "stopped" Move without that mark may
	// have run (v0.1.0 marked a crashed Move stopped when a stop landed on resume), so it counts as started.
	const bool bMoveStarted = MoveStage && !bMoved && !StageNeverStarted(*MoveStage);
	if (bMoved || bMoveStarted || IsStageDone(TEXT("Backup")))
	{
		const FString LaterJob = FindLaterOverlappingJob();
		if (!LaterJob.IsEmpty())
		{
			const FString Unreadable = DescribeUnreadableJobReport(LaterJob);
			Problems.Add(Unreadable.IsEmpty()
				? FString::Printf(TEXT("Job %s changed these folders after this job started. Recover the newer job first."), *LaterJob)
				: Unreadable);
		}
	}
	// Also for a Move that may have started (a v0.1.0 "stopped" Move usually never ran): moving the rest of the source while
	// another job's rollback is half done would carry away files that rollback restored.
	if (!bMoved)
	{
		const FString InterruptedRollback = FindOverlappingInterruptedRollback();
		if (!InterruptedRollback.IsEmpty())
		{
			Problems.Add(FString::Printf(TEXT("The rollback of job %s did not finish and touches these folders. Run its rollback again first; if its report is missing or damaged, repair or delete %s. If it moved a plugin's content, enable that plugin first."), *InterruptedRollback, *GetJobDirectory(InterruptedRollback)));
		}
	}
	if (bMoveStarted)
	{
		if (!bSourceExists && !FileManager.DirectoryExists(*DestinationDir))
		{
			Problems.Add(FString::Printf(TEXT("An earlier run started moving the pack, but neither %s nor %s exists. Check the backup at %s."), *SourceDir, *DestinationDir, *Report.BackupDir));
		}
	}
	else if (!bMoved)
	{
		const bool bDestinationExists = DoesDestinationExist(DestinationDir, DestinationActorsDir, DestinationObjectsDir);

		// A map named like the folder keeps its actor files directly in the folder's actor folder, mixed with the
		// subfolders of the maps inside it, so moving or replacing the folder would take that map's actors too.
		struct FSiblingCheck
		{
			const FString& FolderDir;
			const FString& ActorsDir;
			const FString& ObjectsDir;
		};
		const FSiblingCheck SiblingChecks[] =
		{
			{ SourceDir, SourceActorsDir, SourceObjectsDir },
			{ DestinationDir, DestinationActorsDir, DestinationObjectsDir },
		};
		for (const FSiblingCheck& Check : SiblingChecks)
		{
			const FString SiblingMap = Check.FolderDir + FPackageName::GetMapPackageExtension();
			if (FPaths::FileExists(SiblingMap) && (DirectoryHasFiles(Check.ActorsDir) || DirectoryHasFiles(Check.ObjectsDir)))
			{
				Problems.Add(FString::Printf(TEXT("%s sits next to the folder and shares its actor folder with the maps inside it. Move or rename that map first."), *SiblingMap));
			}
		}

		if (!bSourceExists)
		{
			Problems.Add(FString::Printf(TEXT("The source folder %s does not exist."), *SourceDir));
		}
		if (bDestinationExists && !Job.bReplaceExisting && !IsStageDone(TEXT("ClearDestination")))
		{
			Problems.Add(FString::Printf(TEXT("%s already exists. If this is an update of the same pack, choose Replace."), *Job.Destination));
		}
		if (Job.bReplaceExisting && !Job.bBackup && !Options.bPreview)
		{
			Problems.Add(TEXT("Replacing an existing folder requires a backup."));
		}
		// After a crash part way through ClearDestination the old destination is gone because this job deleted it; that is not a
		// replacement with nothing to replace, and the warning would make the job look as if it never cleared anything.
		// That includes a v0.1.0 clear that crashed after it deleted everything (HasClearedDestination reads that report).
		const bool bClearStarted = !JobDir.IsEmpty() && HasClearedDestination(JobDir, Report);
		if (Job.bReplaceExisting && !Options.bPreview && !bDestinationExists && !IsStageDone(TEXT("ClearDestination")) && !bClearStarted)
		{
			Report.Warnings.AddUnique(FString::Printf(TEXT("Replace was requested but %s does not exist; nothing will be replaced."), *Job.Destination));
		}
	}
	else if (!FileManager.DirectoryExists(*DestinationDir))
	{
		Problems.Add(FString::Printf(TEXT("An earlier run moved the pack, but %s is missing. Check the backup at %s."), *DestinationDir, *Report.BackupDir));
	}

	const TArray<FRedirectPair> MoveRedirects = GetRedirectsForMove(Job.Source, Job.Destination);
	int32 RedirectsToAdd = 0;
	FString RedirectError;
	if (!AddRedirectsToIniFile(GetDefaultEngineIniPath(), MoveRedirects, false, FString(), RedirectsToAdd, RedirectError))
	{
		Problems.Add(RedirectError);
	}
	else if (!CheckLiveRedirectsConflict(MoveRedirects, RedirectError)
		|| !CheckEngineConfigLayersForRedirectClears(MoveRedirects, RedirectError))
	{
		Problems.Add(RedirectError);
	}
	else if (RedirectsToAdd > 0 && !Options.bPreview)
	{
		const FString IniPath = GetDefaultEngineIniPath();
		if (Job.bDryRun)
		{
			// Do not write a probe file during -DryRun; still flag a read-only ini file.
			if (FileManager.FileExists(*IniPath) && FileManager.IsReadOnly(*IniPath))
			{
				Problems.Add(FString::Printf(TEXT("%s is read-only. Check it out or make it writable before moving."), *IniPath));
			}
		}
		else
		{
			FString WriteError;
			if (!CanWriteFile(IniPath, WriteError))
			{
				Problems.Add(WriteError);
			}
		}
	}

	if (Inventory.Packages.IsEmpty() && Problems.IsEmpty())
	{
		FString InventoryError;
		if (!BuildInventory(InventoryRoot, InventoryFiles, InventoryError))
		{
			Problems.Add(InventoryError);
		}
	}
	if (Problems.IsEmpty() && !Inventory.Packages.IsEmpty())
	{
		TArray<FString> SourcePackages;
		SourcePackages.Reserve(Inventory.Packages.Num());
		for (const FAssetMoverPackage& Package : Inventory.Packages)
		{
			SourcePackages.Add(Package.PackageName);
		}
		FString PackageRedirectError;
		if (!CheckLiveRedirectsForPackages(SourcePackages, Job.Source, Job.Destination, PackageRedirectError))
		{
			Problems.Add(PackageRedirectError);
		}
	}

	if (Problems.IsEmpty())
	{
		CheckWriteAccess(ListedFiles, RedirectsToAdd > 0, Problems);
	}
	if (Options.bPreview && Problems.IsEmpty())
	{
		FString PreviewError;
		if (!BuildPreview(PreviewError))
		{
			Problems.Add(PreviewError);
		}
		else if (Options.bDeepCompare)
		{
			FString DeepError;
			if (!BuildDeepCompare(Job.Source, Job.Destination, Report.Preview, DeepError))
			{
				Problems.Add(DeepError);
			}
		}
	}
	// Files someone changed at the destination by hand since the last move recorded it (read only; the backup stays the way back).
	if (Problems.IsEmpty() && Job.bReplaceExisting && !bMoved && !bMoveStarted && !IsStageDone(TEXT("ClearDestination"))
		&& !HasClearedDestination(JobDir, Report) && DoesDestinationExist(DestinationDir, DestinationActorsDir, DestinationObjectsDir))
	{
		CheckLocalChanges(Problems);
	}
	if (Job.bBackup && !Options.bPreview && !IsStageDone(TEXT("Backup")) && Problems.IsEmpty())
	{
		int64 Needed = Inventory.ContentBytes + Inventory.ExternalBytes;
		if (Job.bReplaceExisting)
		{
			Needed += GetDirStats(DestinationDir).Bytes + GetDirStats(DestinationActorsDir).Bytes + GetDirStats(DestinationObjectsDir).Bytes;
		}
		const FString BackupDir = GetDefault<UAssetMoverSettings>()->GetBackupDirectory();
		const bool bBackupInContent = IsInsideAnyContentRoot(BackupDir);
		for (const FString& Protected : { SourceDir, SourceActorsDir, SourceObjectsDir, DestinationDir, DestinationActorsDir, DestinationObjectsDir })
		{
			if (FPaths::IsSamePath(BackupDir, Protected) || FPaths::IsUnderDirectory(BackupDir, Protected)
				|| IsCanonicallyInside(BackupDir, Protected) || bBackupInContent)
			{
				Problems.Add(TEXT("The backup directory must be outside the folders being moved or replaced, and outside every Content folder."));
				break;
			}
		}
		FString SpaceCheckDir = BackupDir;
		if (Job.bDryRun)
		{
			// Do not create directories during -DryRun; walk up to the nearest existing parent to check free space.
			while (!SpaceCheckDir.IsEmpty() && !FileManager.DirectoryExists(*SpaceCheckDir))
			{
				const FString Parent = FPaths::GetPath(SpaceCheckDir);
				if (Parent == SpaceCheckDir)
				{
					break;
				}
				SpaceCheckDir = Parent;
			}
		}
		else if (Problems.IsEmpty() && !FileManager.MakeDirectory(*BackupDir, true))
		{
			Problems.Add(FString::Printf(TEXT("Could not create the backup directory %s."), *BackupDir));
		}
		uint64 TotalBytes = 0;
		uint64 FreeBytes = 0;
		if (Problems.IsEmpty() && !SpaceCheckDir.IsEmpty() && FileManager.DirectoryExists(*SpaceCheckDir)
			&& FPlatformMisc::GetDiskTotalAndFreeSpace(SpaceCheckDir, TotalBytes, FreeBytes)
			&& FreeBytes < static_cast<uint64>(Needed * 1.1))
		{
			Problems.Add(FString::Printf(TEXT("The backup needs about %.1f GB but only %.1f GB is free at %s."),
				Needed / 1073741824.0, FreeBytes / 1073741824.0, *BackupDir));
		}
	}

	if (!Options.bPreview && Problems.IsEmpty())
	{
		ForecastDiskSpace(ListedFiles, Problems);
	}

	if (!Problems.IsEmpty())
	{
		for (int32 Index = 1; Index < Problems.Num(); ++Index)
		{
			Report.Errors.AddUnique(Problems[Index]);
		}
		OutDetail = Problems[0];
		return false;
	}

	// An optional, read-only inventory of each World Partition map's actors, taken before anything moves.
	if (Report.bActorIdentityRequested && !Job.bDryRun && !Options.bPreview && bSourceExists && !bMoved && !bMoveStarted && !Inventory.Packages.IsEmpty())
	{
		if (!CaptureActorInventories(OutDetail))
		{
			return false;
		}
	}

	int32 Maps = 0;
	int32 Vfx = 0;
	for (const FAssetMoverPackage& Package : Inventory.Packages)
	{
		Maps += Package.bIsMap ? 1 : 0;
		Vfx += Package.bIsVfx ? 1 : 0;
	}
	OutDetail = FString::Printf(TEXT("%d packages (%d maps, %d VFX), %d actor files, %d object files, %.1f MB."),
		Inventory.Packages.Num(), Maps, Vfx, Inventory.ExternalActorFiles, Inventory.ExternalObjectFiles,
		(Inventory.ContentBytes + Inventory.ExternalBytes) / 1048576.0);
	return true;
}

bool FAssetMoverPipeline::BuildInventory(const FString& RootDir, const TArray<FString>& Files, FString& OutError)
{
	const bool bAtSource = RootDir.Equals(SourceDir, ESearchCase::CaseSensitive);
	const FString& Root = bAtSource ? Job.Source : Job.Destination;

	IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	AssetRegistry.ScanPathsSynchronous({ Root }, true);
	TArray<FAssetData> Assets;
	AssetRegistry.GetAssetsByPath(FName(*Root), Assets, true, true);

	TMap<FString, FString> ClassByPackage;
	for (const FAssetData& Asset : Assets)
	{
		const FString PackageName = Asset.PackageName.ToString();
		const FString ClassName = Asset.AssetClassPath.GetAssetName().ToString();
		const bool bMainAsset = Asset.AssetName.ToString() == FPackageName::GetShortName(PackageName);
		if (bMainAsset || !ClassByPackage.Contains(PackageName))
		{
			ClassByPackage.Add(PackageName, ClassName);
		}
	}

	Inventory = FAssetMoverInventory();
	for (FString File : Files)
	{
		FPaths::NormalizeFilename(File);
		++Inventory.ContentFiles;
		Inventory.ContentBytes += FMath::Max<int64>(0, IFileManager::Get().FileSize(*File));
		if (!IsPackageFile(File))
		{
			continue;
		}

		const FString Relative = FPaths::ChangeExtension(File.Mid(RootDir.Len() + 1), TEXT(""));
		const FString PackageNameAtRoot = Root + TEXT("/") + Relative;

		FAssetMoverPackage Package;
		Package.PackageName = Job.Source + TEXT("/") + Relative;
		Package.bIsMap = File.EndsWith(FPackageName::GetMapPackageExtension(), ESearchCase::IgnoreCase);
		const FString* ClassName = ClassByPackage.Find(PackageNameAtRoot);
		Package.ClassName = ClassName ? *ClassName : (Package.bIsMap ? FString(TEXT("World")) : FString(TEXT("Unknown")));
		Package.bIsVfx = IsVfxClass(Package.ClassName);
		Package.Priority = GetResavePriority(Package.ClassName);
		Inventory.Packages.Add(Package);
	}
	Inventory.Packages.Sort([](const FAssetMoverPackage& A, const FAssetMoverPackage& B) { return A.PackageName < B.PackageName; });

	const FDirStats Actors = GetDirStats(bAtSource ? SourceActorsDir : DestinationActorsDir);
	const FDirStats Objects = GetDirStats(bAtSource ? SourceObjectsDir : DestinationObjectsDir);
	Inventory.ExternalActorFiles = Actors.Files;
	Inventory.ExternalObjectFiles = Objects.Files;
	Inventory.ExternalBytes = Actors.Bytes + Objects.Bytes;

	if (Inventory.Packages.IsEmpty())
	{
		OutError = FString::Printf(TEXT("No packages were found in %s."), *RootDir);
		return false;
	}
	if (!SaveJson(Inventory, JobDir / TEXT("inventory.json")))
	{
		OutError = FString::Printf(TEXT("Could not write %s."), *(JobDir / TEXT("inventory.json")));
		return false;
	}
	return true;
}

bool FAssetMoverPipeline::StageBackup(FString& OutDetail, bool& bOutSkipped)
{
	if (!Job.bBackup)
	{
		bOutSkipped = true;
		Report.Warnings.AddUnique(TEXT("No backup was taken (backup was turned off)."));
		OutDetail = TEXT("Backup turned off.");
		return true;
	}

	const FString BackupRoot = GetDefault<UAssetMoverSettings>()->GetBackupDirectory() / Job.JobId;
	Report.ProjectFile = GetProjectFileFull();
	// Report.BackupDir and what is recorded under it are set only once this job owns the folder: a refused folder belongs to
	// another job or project (or is a v0.1.0 backup), and recording it would let Cleanup or a rollback treat it as this job's.

	struct FBackupCopy
	{
		FString Source;
		FString RelativeSubdir;
	};
	TArray<FBackupCopy> Copies =
	{
		{ SourceDir, TEXT("Source") },
		{ SourceActorsDir, TEXT("ExternalActors") },
		{ SourceObjectsDir, TEXT("ExternalObjects") },
	};
	if (Job.bReplaceExisting)
	{
		Copies.Add({ DestinationDir, TEXT("Replaced/Content") });
		Copies.Add({ DestinationActorsDir, TEXT("Replaced/ExternalActors") });
		Copies.Add({ DestinationObjectsDir, TEXT("Replaced/ExternalObjects") });
	}

	// A backup directory that is a link into the project would make the backup copy delete or overwrite live content.
	for (const FString& Protected : { SourceDir, SourceActorsDir, SourceObjectsDir, DestinationDir, DestinationActorsDir, DestinationObjectsDir })
	{
		if (ArePathsCanonicallyOverlapping(BackupRoot, Protected))
		{
			OutDetail = FString::Printf(TEXT("Backup verification failed: the backup folder %s resolves to the same place as, or inside, %s. Choose a backup directory outside the folders being moved or replaced."), *BackupRoot, *Protected);
			return false;
		}
	}

	if (IsInsideAnyContentRoot(BackupRoot))
	{
		OutDetail = FString::Printf(TEXT("Backup verification failed: the backup folder %s is inside a Content folder, where the editor would load the copies as assets. Choose a backup directory outside every Content folder."), *BackupRoot);
		return false;
	}
	// Only delete inside a folder this job claimed. A custom job id can name another project's backup (the backup directory may be
	// shared) or a v0.1.0 backup, which has no owner marker; the marker names the project for that reason.
	{
		FString ClaimError;
		// A job whose Backup was interrupted under a version that wrote no owner marker left a half-written folder without one. It is
		// this job's when it lies in this project's own backup folder (no other project writes there); a shared or custom backup
		// directory could hold another project's backup with the same job id, so that still needs a hand check.
		const bool bAdopt = Report.bLegacyBackupInterrupted && IsPathUnderCurrentProjectDir(BackupRoot);
		if (!ClaimBackupFolder(BackupRoot, Job.JobId, CanonicalProjectPath(GetProjectFileFull()), ClaimError, bAdopt))
		{
			OutDetail = TEXT("Backup verification failed: ") + ClaimError;
			return false;
		}
		Report.bLegacyBackupInterrupted = false;
	}
	Report.BackupDir = BackupRoot;
	Report.BackedUpSubdirs.Reset();
	Report.BackupRoots.Reset();

	FDirStats Total;
	for (int32 Index = 0; Index < Copies.Num(); ++Index)
	{
		const FBackupCopy& Copy = Copies[Index];
		const FString To = BackupRoot / Copy.RelativeSubdir;
		// A retry may find the backup folder or its Replaced folder swapped for a link. Deleting through it would remove the linked target.
		if (HasLinkedPathComponent(To, BackupRoot))
		{
			OutDetail = FString::Printf(TEXT("Backup verification failed: %s or one of its parent folders is a symbolic link or reparse point, so the backup was not written."), *To);
			return false;
		}
		if (!IFileManager::Get().DirectoryExists(*Copy.Source))
		{
			FString CleanupError;
			if (!RunBlocking([&CleanupError, To]() { return DeleteDirectory(To, CleanupError); }))
			{
				OutDetail = CleanupError;
				return false;
			}
			continue;
		}
		SetProgress(Index, Copies.Num(), Copy.Source, FString::Printf(TEXT("Copying %s to the backup"), *FPaths::GetCleanFilename(Copy.Source)));
		FString Error;
		FDirStats Stats;
		const FString From = Copy.Source;
		if (!RunBlocking([&Error, &Stats, From, To]() { return DeleteDirectory(To, Error) && CopyDirectory(From, To, Error) && ((Stats = GetDirStats(To)), true); }))
		{
			OutDetail = Error;
			return false;
		}
		Report.BackedUpSubdirs.AddUnique(Copy.RelativeSubdir);
		FAssetMoverBackupRoot& RootEntry = Report.BackupRoots.AddDefaulted_GetRef();
		RootEntry.Subdir = Copy.RelativeSubdir;
		RootEntry.Files = Stats.Files;
		RootEntry.Bytes = Stats.Bytes;
		Total.Files += Stats.Files;
		Total.Bytes += Stats.Bytes;
	}

	FAssetMoverBackupManifest Manifest;
	FString ManifestError;
	if (!RunBlocking([&BackupRoot, Subdirs = Report.BackedUpSubdirs, &Manifest, &ManifestError]()
		{
			return BuildBackupManifest(BackupRoot, Subdirs, Manifest, ManifestError);
		}))
	{
		OutDetail = ManifestError;
		return false;
	}
	if (!SaveJson(Manifest, JobDir / TEXT("backup-manifest.json")))
	{
		OutDetail = FString::Printf(TEXT("Could not write backup manifest %s."), *(JobDir / TEXT("backup-manifest.json")));
		return false;
	}

	OutDetail = FString::Printf(TEXT("%d files, %.1f MB in %s."), Total.Files, Total.Bytes / 1048576.0, *BackupRoot);
	return true;
}

bool FAssetMoverPipeline::StageClearDestination(FString& OutDetail, bool& bOutSkipped)
{
	if (!Job.bReplaceExisting)
	{
		bOutSkipped = true;
		OutDetail = TEXT("Nothing to replace.");
		return true;
	}
	if (!Job.bBackup || !IsStageDone(TEXT("Backup")) || Report.BackupDir.IsEmpty())
	{
		OutDetail = TEXT("Replacing needs a finished backup first.");
		return false;
	}
	// The backup must still be this job's: a rollback refuses a folder whose owner marker is damaged or names another job or
	// project, so deleting the destination now could leave nothing that can put it back.
	{
		FString OwnerReason;
		if (!CheckBackupOwnerMarker(Report.BackupDir, Job.JobId, OwnerReason))
		{
			OutDetail = TEXT("Replacing blocked: ") + OwnerReason;
			return false;
		}
	}
	const FString LaterJob = FindLaterOverlappingJob();
	if (!LaterJob.IsEmpty())
	{
		const FString Unreadable = DescribeUnreadableJobReport(LaterJob);
		OutDetail = Unreadable.IsEmpty()
			? FString::Printf(TEXT("Job %s changed these folders after Backup ran. Recover the newer job first."), *LaterJob)
			: Unreadable;
		return false;
	}

	const TPair<FString, FString> DestinationMountChecks[] =
	{
		{ Job.Destination, DestinationDir },
		{ GetExternalActorsPath(Job.Destination), DestinationActorsDir },
		{ GetExternalObjectsPath(Job.Destination), DestinationObjectsDir },
	};
	for (const TPair<FString, FString>& Check : DestinationMountChecks)
	{
		if (!IsDirectoryInsideMountContent(Check.Key, Check.Value, OutDetail))
		{
			return false;
		}
	}
	for (const FString& DestinationPath : { DestinationDir, DestinationActorsDir, DestinationObjectsDir })
	{
		if (IFileManager::Get().FileExists(*DestinationPath))
		{
			OutDetail = FString::Printf(TEXT("%s is a file, not a folder."), *DestinationPath);
			return false;
		}
	}
	const TPair<FString, FString> OverlapChecks[] =
	{
		{ SourceDir, DestinationDir },
		{ SourceActorsDir, DestinationActorsDir },
		{ SourceObjectsDir, DestinationObjectsDir },
	};
	for (const TPair<FString, FString>& Overlap : OverlapChecks)
	{
		if (ArePathsCanonicallyOverlapping(Overlap.Key, Overlap.Value))
		{
			OutDetail = FString::Printf(TEXT("Source %s and destination %s resolve to the same or overlapping folders on disk."), *Overlap.Key, *Overlap.Value);
			return false;
		}
	}

	const FString ManifestPath = JobDir / TEXT("backup-manifest.json");
	if (Job.bBackup && (FPaths::FileExists(ManifestPath) || !Report.BackupRoots.IsEmpty()))
	{
		TArray<FString> AllowedSubdirs;
		for (const FAssetMoverBackupRoot& BackupRoot : Report.BackupRoots)
		{
			AllowedSubdirs.AddUnique(BackupRoot.Subdir);
		}
		if (AllowedSubdirs.IsEmpty())
		{
			AllowedSubdirs = Report.BackedUpSubdirs;
		}
		FAssetMoverBackupManifest Manifest;
		if (!LoadJson(Manifest, ManifestPath))
		{
			OutDetail = FString::Printf(TEXT("Backup manifest %s is unreadable, so %s was not deleted."), *ManifestPath, *Job.Destination);
			return false;
		}
		FString ManifestVerifyError;
		const bool bManifestOk = RunBlocking([this, &Manifest, &ManifestVerifyError, &AllowedSubdirs]()
		{
			return VerifyBackupManifest(Report.BackupDir, Manifest, ManifestVerifyError, &AllowedSubdirs);
		});
		if (!bManifestOk)
		{
			OutDetail = ManifestVerifyError;
			return false;
		}
	}

	const TPair<FString, const TCHAR*> Targets[] =
	{
		{ DestinationDir, TEXT("Replaced/Content") },
		{ DestinationActorsDir, TEXT("Replaced/ExternalActors") },
		{ DestinationObjectsDir, TEXT("Replaced/ExternalObjects") },
	};
	// Verify every file still present at the destination matches the backup byte-for-byte before deleting.
	// Using a subset check lets resume finish after a partial delete while still refusing newly added or modified files.
	FString VerifyError;
	const bool bMatchesBackup = RunBlocking([this, &Targets, &VerifyError]()
	{
		IFileManager& Files = IFileManager::Get();
		for (const TPair<FString, const TCHAR*>& Target : Targets)
		{
			if (!Files.DirectoryExists(*Target.Key))
			{
				continue;
			}
			const FString BackupCopy = Report.BackupDir / Target.Value;
			if (!Files.DirectoryExists(*BackupCopy) || HasLinkedPathComponent(BackupCopy, Report.BackupDir) || !HaveIdenticalSubsetFiles(Target.Key, BackupCopy))
			{
				VerifyError = FString::Printf(TEXT("%s contains files that were added or changed since the backup was taken, so it was not deleted. Start a new move or restore from backup."), *Target.Key);
				return false;
			}
		}
		return true;
	});
	if (!bMatchesBackup)
	{
		OutDetail = VerifyError;
		return false;
	}

	// Repeated here, right before the deletion: the destination may have been edited while the backup was taken. Once a clear has
	// begun its marker exists and the files it already deleted would only look like local changes.
	if (Options.LocalChanges == EAssetMoverLocalChangesPolicy::Block && !FPaths::FileExists(JobDir / TEXT("clear-started.txt")))
	{
		TArray<FString> LocalProblems;
		CheckLocalChanges(LocalProblems);
		if (!LocalProblems.IsEmpty())
		{
			OutDetail = LocalProblems[0];
			return false;
		}
	}

	// Written before the first deletion: from here on the old pack may be partly or wholly gone, so the replacement has to be
	// installed. A stage that refused before this point deleted nothing and leaves no marker.
	bool bAnythingToDelete = false;
	for (const TPair<FString, const TCHAR*>& Target : Targets)
	{
		bAnythingToDelete |= IFileManager::Get().DirectoryExists(*Target.Key);
	}
	if (bAnythingToDelete && !WriteTextAtomically(JobDir / TEXT("clear-started.txt"), Job.JobId))
	{
		OutDetail = FString::Printf(TEXT("Could not write %s, so nothing was deleted."), *(JobDir / TEXT("clear-started.txt")));
		return false;
	}
	for (const TPair<FString, const TCHAR*>& Target : Targets)
	{
		if (!IFileManager::Get().DirectoryExists(*Target.Key))
		{
			continue;
		}
		FString Error;
		const FString Directory = Target.Key;
		if (!RunBlocking([&Error, Directory]() { return DeleteDirectory(Directory, Error); }))
		{
			OutDetail = Error;
			return false;
		}
	}
	OutDetail = FString::Printf(TEXT("Removed the previous %s (kept in the backup)."), *Job.Destination);
	return true;
}

bool FAssetMoverPipeline::StageMove(FString& OutDetail, bool& bOutSkipped)
{
	struct FMove
	{
		FString From;
		FString To;
		const TCHAR* Label;
	};
	const FMove Moves[] =
	{
		{ SourceDir, DestinationDir, TEXT("content") },
		{ SourceActorsDir, DestinationActorsDir, TEXT("actor files") },
		{ SourceObjectsDir, DestinationObjectsDir, TEXT("object files") },
	};

	TArray<FString> Moved;
	for (const FMove& Move : Moves)
	{
		const bool bPending = HasPendingDirectoryMove(Move.From, Move.To);
		if (!bPending && !IFileManager::Get().DirectoryExists(*Move.From))
		{
			continue;
		}
		if (!bPending && IFileManager::Get().DirectoryExists(*Move.To))
		{
			OutDetail = FString::Printf(TEXT("Both %s and %s exist. Reconcile them by hand (the backup is in %s), then run the job again."),
				*Move.From, *Move.To, *Report.BackupDir);
			return false;
		}
		// Written before the first folder moves, so a Move that failed or stopped without it is known to have moved nothing
		// (MayHaveMoved; rollback ordering then ignores it).
		const FString MoveStartedPath = JobDir / TEXT("move-started.txt");
		if (!FPaths::FileExists(MoveStartedPath) && !WriteTextAtomically(MoveStartedPath, Job.JobId))
		{
			OutDetail = FString::Printf(TEXT("Could not write %s, so nothing was moved."), *MoveStartedPath);
			return false;
		}
		SetProgress(Moved.Num(), UE_ARRAY_COUNT(Moves), Move.From, FString::Printf(TEXT("Moving the %s"), Move.Label));
		FString Error;
		const FString From = Move.From;
		const FString To = Move.To;
		if (!RunBlocking([&Error, From, To]() { return MoveDirectory(From, To, Error); }))
		{
			OutDetail = Error;
			return false;
		}
		Moved.Add(Move.Label);
	}

	if (!IFileManager::Get().DirectoryExists(*DestinationDir))
	{
		OutDetail = FString::Printf(TEXT("%s is missing after the move."), *DestinationDir);
		return false;
	}
	OutDetail = Moved.IsEmpty() ? FString(TEXT("Already moved.")) : FString::Printf(TEXT("Moved the %s."), *FString::Join(Moved, TEXT(", ")));
	return true;
}

bool FAssetMoverPipeline::StageRedirect(FString& OutDetail, bool& bOutSkipped)
{
	int32 Added = 0;
	FString Error;
	const TArray<FRedirectPair> Redirects = GetRedirectsForMove(Job.Source, Job.Destination);
	const FString BeforePath = JobDir / TEXT("DefaultEngine.ini.before");
	if (!AddRedirectsToIniFile(GetDefaultEngineIniPath(), Redirects, true, BeforePath, Added, Error))
	{
		OutDetail = Error;
		return false;
	}
	bool bAddedByThisJob = Added > 0;
	// If a prior run crashed right after replacing DefaultEngine.ini, Added is 0 on resume; recover ownership from .before.
	if (!bAddedByThisJob && !Report.bRedirectAdded && FPaths::FileExists(BeforePath))
	{
		FString BeforeText;
		if (FFileHelper::LoadFileToString(BeforeText, *BeforePath))
		{
			for (const FRedirectPair& Pair : Redirects)
			{
				FString Unused, UnusedError;
				if (AddRedirectToIniText(BeforeText, Pair.OldRoot, Pair.NewRoot, Unused, UnusedError) == ERedirectEdit::Added)
				{
					bAddedByThisJob = true;
					break;
				}
			}
		}
	}
	Report.bRedirectAdded = Report.bRedirectAdded || bAddedByThisJob;
	OutDetail = Added > 0
		? FString::Printf(TEXT("Added %d redirects to Config/DefaultEngine.ini, for the folder and its actor and object folders: %s"), Added, *MakeRedirectLine(Job.Source, Job.Destination))
		: FString(TEXT("Verified the redirects are in Config/DefaultEngine.ini."));
	return true;
}

TArray<FString> FAssetMoverPipeline::GetOrderedPackages(bool bMaps, bool bVfx) const
{
	TArray<FAssetMoverPackage> Selected = Inventory.Packages.FilterByPredicate([bMaps, bVfx](const FAssetMoverPackage& Package)
	{
		return Package.bIsMap == bMaps && (bMaps || Package.bIsVfx == bVfx);
	});
	Selected.Sort([](const FAssetMoverPackage& A, const FAssetMoverPackage& B)
	{
		return A.Priority != B.Priority ? A.Priority < B.Priority : A.PackageName < B.PackageName;
	});

	TArray<FString> Names;
	for (const FAssetMoverPackage& Package : Selected)
	{
		const FString NewName = RemapPackageName(Package.PackageName, Job.Source, Job.Destination);
		if (!NewName.IsEmpty() && !Report.CrashedPackages.Contains(NewName))
		{
			Names.Add(NewName);
		}
	}
	return Names;
}

bool FAssetMoverPipeline::StageResaveAssets(FString& OutDetail, bool& bOutSkipped)
{
	const bool bSelective = !Report.RetryPackages.IsEmpty();
	TArray<FString> Failures;
	int32 Resaved = bSelective ? Report.PackagesResaved : 0;
	if (bSelective)
	{
		TSet<FString> PreviouslyFailed;
		for (const FString& Problem : Report.PackagesNotResaved)
		{
			const FString Package = PackageInProblem(Problem);
			PreviouslyFailed.Add(Package);
			if (!Report.RetryPackages.Contains(Package) || Report.CrashedPackages.Contains(Package))
			{
				Failures.Add(Problem);
			}
		}
		for (const FAssetMoverPackage& Package : Inventory.Packages)
		{
			const FString Name = RemapPackageName(Package.PackageName, Job.Source, Job.Destination);
			if (!Package.bIsMap && Report.RetryPackages.Contains(Name) && !PreviouslyFailed.Contains(Name))
			{
				Resaved = FMath::Max(0, Resaved - 1);
			}
		}
	}
	for (const bool bVfx : { false, true })
	{
		TArray<FString> Packages = GetOrderedPackages(false, bVfx);
		if (bSelective)
		{
			Packages.RemoveAll([this](const FString& Package) { return !Report.RetryPackages.Contains(Package); });
		}
		if (Packages.IsEmpty())
		{
			continue;
		}
		FAssetMoverWorkerReport WorkerReport;
		WorkerMessage = bVfx ? TEXT("Resaving effects") : TEXT("Resaving assets");
		if (!RunWorkerPasses(bVfx ? TEXT("resave-vfx") : TEXT("resave-assets"), TEXT("resave"), Packages, FString(), WorkerReport))
		{
			OutDetail = Report.Errors.IsEmpty() ? FString(TEXT("A resave worker stopped unexpectedly.")) : Report.Errors.Last();
			return false;
		}
		for (const FAssetMoverWorkerItem& Item : WorkerReport.Items)
		{
			if (Item.Result == TEXT("saved"))
			{
				++Resaved;
			}
			else
			{
				Failures.AddUnique(DescribeItem(Item));
			}
		}
	}
	Report.PackagesResaved = Resaved;
	Report.PackagesNotResaved = MoveTemp(Failures);
	OutDetail = FString::Printf(TEXT("%d packages resaved, %d left as they were (they load through the redirect)."), Resaved, Report.PackagesNotResaved.Num());
	return true;
}

bool FAssetMoverPipeline::StageRehomeActors(FString& OutDetail, bool& bOutSkipped)
{
	// The asset registry ignores an actor file whose folder does not match the map path recorded inside it
	// (FAssetRegistryImpl::ShouldSkipGatheredAsset), and World Partition and ULevel find external actors only through
	// the registry. After the disk move every actor file still records the old map path, so the maps would open empty
	// and ResavePackages would find no actors to resave. Loading each actor file into its map through the redirect,
	// then saving it, records the new path.
	//
	// An actor retry (-RetryActorsFor=) redoes the chosen actor files of one map. Everything else the earlier run recorded
	// stays as it was: the other maps' counts and failures, and this map's findings that were not selected.
	const bool bActorRetry = !Report.RetryActorMap.IsEmpty();
	const bool bWholeMapRetry = bActorRetry && Report.RetryActorPackages.IsEmpty();
	if (!bActorRetry)
	{
		Report.ActorFilesRehomed = 0;
		Report.ActorFilesNotRehomed.Reset();
		Report.ActorFailures.Reset();
	}

	const TArray<FString> Maps = GetOrderedPackages(true, false);
	int32 MapsWithActors = 0;
	// A map-level load diagnostic is one report entry that stands for every actor file of that map.
	int32 ActorFilesCoveredByMapEntries = 0;
	for (int32 MapIndex = 0; MapIndex < Maps.Num(); ++MapIndex)
	{
		const FString& MapName = Maps[MapIndex];
		if (bActorRetry && !MapName.Equals(Report.RetryActorMap, ESearchCase::IgnoreCase))
		{
			continue;
		}
		FString ActorsDir;
		if (!ContentPathToDirectory(ULevel::GetExternalActorsPath(MapName), ActorsDir) || !IFileManager::Get().DirectoryExists(*ActorsDir))
		{
			continue;
		}

		auto IsSelected = [this, bActorRetry, bWholeMapRetry](const FString& PackageName)
		{
			return !bActorRetry || bWholeMapRetry || Report.RetryActorPackages.ContainsByPredicate([&PackageName](const FString& Actor) { return Actor.Equals(PackageName, ESearchCase::IgnoreCase); });
		};

		TArray<FString> Files;
		IFileManager::Get().FindFilesRecursive(Files, *ActorsDir, *(TEXT("*") + FPackageName::GetAssetPackageExtension()), true, false);
		TArray<FString> Packages;
		TArray<FString> NewNotRehomed;
		TArray<FAssetMoverActorFailure> NewFailures;
		for (const FString& File : Files)
		{
			FString PackageName;
			if (!FPackageName::TryConvertFilenameToLongPackageName(File, PackageName))
			{
				if (!bActorRetry)
				{
					NewNotRehomed.AddUnique(FString::Printf(TEXT("%s (not a valid package path)"), *File));
					NewFailures.Add(Retry::MakeFailure(MapName, File, TEXT("invalid_path"), {}, false));
				}
			}
			else if (!IsSelected(PackageName))
			{
				continue;
			}
			else if (Report.CrashedPackages.Contains(PackageName))
			{
				NewNotRehomed.AddUnique(FString::Printf(TEXT("%s (a worker crashed on it)"), *PackageName));
				NewFailures.Add(Retry::MakeFailure(MapName, PackageName, TEXT("crashed"), {}, false));
			}
			else
			{
				Packages.Add(PackageName);
			}
		}

		// Puts what this map's pass found into the report. A retry first drops the findings it is redoing, and only those.
		auto CommitOutcome = [this, &MapName, bActorRetry, bWholeMapRetry, &NewNotRehomed, &NewFailures]()
		{
			if (bActorRetry)
			{
				TArray<FString> Attempted = Report.RetryActorPackages;
				Report.ActorFilesNotRehomed.RemoveAll([&](const FString& Entry)
				{
					return (bWholeMapRetry && Entry.StartsWith(MapName + TEXT(":")))
						|| Attempted.ContainsByPredicate([&Entry](const FString& Actor) { return Actor.Equals(PackageInProblem(Entry), ESearchCase::IgnoreCase); });
				});
				Retry::MergeOutcome(Report.ActorFailures, MapName, bWholeMapRetry ? TArray<FString>() : Attempted, NewFailures);
			}
			else
			{
				Report.ActorFailures.Append(NewFailures);
			}
			for (const FString& Entry : NewNotRehomed)
			{
				Report.ActorFilesNotRehomed.AddUnique(Entry);
			}
		};

		if (Packages.IsEmpty())
		{
			CommitOutcome();
			continue;
		}
		if (ShouldStop(FString::Printf(TEXT("updating the actor files of %s"), *FPackageName::GetShortName(MapName)), OutDetail))
		{
			return false;
		}
		++MapsWithActors;

		// One process per map, like the map resave.
		FAssetMoverWorkerReport WorkerReport;
		WorkerMessage = FString::Printf(TEXT("Updating actor files in %s (map %d of %d)"), *FPackageName::GetShortName(MapName), MapIndex + 1, Maps.Num());
		const FString Label = FString::Printf(TEXT("rehome-%02d-%s"), MapIndex + 1, *FPackageName::GetShortName(MapName));
		if (!RunWorkerPasses(Label, TEXT("rehome"), Packages, MapName, WorkerReport))
		{
			OutDetail = Report.Errors.IsEmpty() ? FString(TEXT("A rehome worker stopped unexpectedly.")) : Report.Errors.Last();
			return false;
		}

		for (const FAssetMoverWorkerItem& Item : WorkerReport.Items)
		{
			if (Item.PackageName == MapName)
			{
				if (Item.Result == TEXT("load_failed") || Item.Result == TEXT("skipped_errors"))
				{
					const FString Reason = Item.Messages.IsEmpty() ? FString() : (TEXT(" (") + Item.Messages[0] + TEXT(")"));
					NewNotRehomed.AddUnique(FString::Printf(
						TEXT("%s: the map reported load problems%s, so none of its %d actor files were rewritten"),
						*MapName, *Reason, Packages.Num()));
					NewFailures.Add(Retry::MakeFailure(MapName, FString(), Item.Result, Item.Messages, true));
					ActorFilesCoveredByMapEntries += FMath::Max(0, Packages.Num() - 1);
				}
			}
			else if (Item.Result == TEXT("saved"))
			{
				// A retry may redo files the earlier run already counted; only one it had recorded as failed is new.
				if (!bActorRetry || Report.ActorFilesNotRehomed.ContainsByPredicate([&Item, &MapName](const FString& Entry)
					{
						return Entry.StartsWith(MapName + TEXT(":")) || PackageInProblem(Entry).Equals(Item.PackageName, ESearchCase::IgnoreCase);
					}))
				{
					++Report.ActorFilesRehomed;
				}
			}
			else
			{
				NewNotRehomed.AddUnique(DescribeItem(Item));
				NewFailures.Add(Retry::MakeFailure(MapName, Item.PackageName, Item.Result, Item.Messages, false));
			}
		}
		CommitOutcome();
		if (!SaveReport())
		{
			OutDetail = TEXT("Could not checkpoint the actor rehome stage.");
			return false;
		}
	}

	if (MapsWithActors == 0)
	{
		bOutSkipped = true;
		OutDetail = TEXT("No maps with actor files.");
		return true;
	}
	OutDetail = FString::Printf(TEXT("%d actor files in %d maps now record their new map path; %d could not be rewritten."),
		Report.ActorFilesRehomed, MapsWithActors, Report.ActorFilesNotRehomed.Num() + ActorFilesCoveredByMapEntries);
	return true;
}

bool FAssetMoverPipeline::StageResaveMaps(FString& OutDetail, bool& bOutSkipped)
{
	const TArray<FString> Maps = GetOrderedPackages(true, false);
	if (Maps.IsEmpty())
	{
		bOutSkipped = true;
		OutDetail = TEXT("No maps.");
		return true;
	}

	for (int32 MapIndex = 0; MapIndex < Maps.Num(); ++MapIndex)
	{
		const FString& MapName = Maps[MapIndex];
		if (!Report.RetryPackages.IsEmpty() && !Report.RetryPackages.Contains(MapName))
		{
			continue;
		}
		if (Report.Maps.ContainsByPredicate([&MapName](const FAssetMoverMapResult& Result) { return Result.PackageName == MapName; }))
		{
			// The result was checkpointed but a crash may have come before the snapshot was committed. Finish that now so
			// a stale complete.txt cannot later look like an unrestored snapshot.
			const FString DoneSnapshotDir = GetMapSnapshotDir(MapName);
			const FString DoneComplete = DoneSnapshotDir / TEXT("complete.txt");
			if (FPaths::FileExists(DoneComplete) && !HasLinkedPathComponent(DoneSnapshotDir, JobDir / TEXT("snapshots")))
			{
				WriteTextAtomically(DoneSnapshotDir / TEXT("committed.txt"), MapName);
				if (IFileManager::Get().Delete(*DoneComplete, false, true, true))
				{
					FString IgnoredCleanup;
					RemoveMapSnapshot(DoneSnapshotDir, JobDir / TEXT("snapshots"), IgnoredCleanup);
				}
			}
			continue;
		}
		if (ShouldStop(FString::Printf(TEXT("resaving %s"), *FPackageName::GetShortName(MapName)), OutDetail))
		{
			return false;
		}
		SetProgress(MapIndex, Maps.Num(), MapName, FString::Printf(TEXT("Resaving %s (map %d of %d)"), *FPackageName::GetShortName(MapName), MapIndex + 1, Maps.Num()));

		// Snapshot the map's current files so a failed resave can be undone. A finished snapshot without a committed
		// marker means an earlier resave stopped half way, so put that snapshot back first.
		FString Error;
		const FString SnapshotDir = GetMapSnapshotDir(MapName);
		const bool bInterrupted = FPaths::FileExists(SnapshotDir / TEXT("complete.txt"))
			&& !FPaths::FileExists(SnapshotDir / TEXT("committed.txt"));
		bool bInterruptedLegacySnapshot = false;
		if (bInterrupted)
		{
			FString MarkerText;
			if (!FFileHelper::LoadFileToString(MarkerText, *(SnapshotDir / TEXT("complete.txt"))))
			{
				bUnsafeToRelaunch = true;
				OutDetail = FString::Printf(TEXT("Could not read the snapshot marker %s, so the snapshot of %s was not restored."), *(SnapshotDir / TEXT("complete.txt")), *MapName);
				return false;
			}
			bInterruptedLegacySnapshot = !MarkerText.Contains(TEXT("builtdata=1"));

			FString ParkedDir;
			if (!RunBlocking([this, &Error, &MapName, &ParkedDir]() { return CopyMapFiles(MapName, false, Error, &ParkedDir); }))
			{
				bUnsafeToRelaunch = true;
				OutDetail = FString::Printf(TEXT("Could not restore the snapshot of %s: %s"), *MapName, *Error);
				return false;
			}
			if (!ParkedDir.IsEmpty())
			{
				Report.Warnings.AddUnique(FString::Printf(
					TEXT("Restored an interrupted snapshot of %s; previous live map files were kept in %s."),
					*MapName, *ParkedDir));
			}
		}

		FAssetMoverMapResult Result;
		Result.PackageName = MapName;
		const FString Relative = MapName.Mid(Job.Destination.Len() + 1);
		TArray<FString> Files = { DestinationDir / Relative + FPackageName::GetMapPackageExtension() };
		for (const FString& Directory : { DestinationActorsDir / Relative, DestinationObjectsDir / Relative })
		{
			IFileManager::Get().FindFilesRecursive(Files, *Directory, *(TEXT("*") + FPackageName::GetAssetPackageExtension()), true, false, false);
		}
		TArray<FRedirectPair> Redirects = GetRedirectsForMove(Job.Source, Job.Destination);
		Redirects.Append(Options.BatchRedirects);
		TArray<FPackageReferences> Before;
		TArray<FString> PackageNames;
		FString Why;
		for (const FString& File : Files)
		{
			FString& PackageName = PackageNames.AddDefaulted_GetRef();
			if (!FPackageName::TryConvertFilenameToLongPackageName(File, PackageName))
			{
				Why = FString::Printf(TEXT("could not identify package %s"), *File);
				break;
			}
			FPackageReferences& References = Before.AddDefaulted_GetRef();
			if (!ReadPackageReferences(File, PackageName, Redirects, References, Why) || !CheckPackageImports(References, PackageName, Why))
			{
				break;
			}
		}

		if (Why.IsEmpty())
		{
			if ((!bInterrupted || bInterruptedLegacySnapshot) && !RunBlocking([this, &Error, &MapName]() { return CopyMapFiles(MapName, true, Error); }))
			{
				OutDetail = FString::Printf(TEXT("Could not take the snapshot of %s: %s"), *MapName, *Error);
				return false;
			}
			// One process per map: initializing several World Partition maps in one process can assert.
			const FString Label = TEXT("resave-map-") + FPackageName::GetShortName(MapName);
			const FString Arguments = FString::Printf(TEXT("-run=ResavePackages -Package=%s -SkipFails -GCFREQ=500"), *MapName);
			FString TimeoutReason;
			const EChildResult ChildResult = RunChild(Label, Arguments, Result.ExitCode, Result.LogPath, TimeoutReason);
			if (ChildResult == EChildResult::TimedOut)
			{
				OutDetail = FString::Printf(TEXT("%s The snapshot of %s was kept."), *TimeoutReason, *MapName);
				return false;
			}
			if (ChildResult == EChildResult::Failed)
			{
				OutDetail = FString::Printf(TEXT("Could not complete the resave process for %s. The snapshot was kept."), *MapName);
				return false;
			}
			const FChildLogEnd LogEnd = ReadChildLogEnd(Result.LogPath);
			if (!LogEnd.bCommandletFinished || LogEnd.CommandletResult != 0 || (Result.ExitCode != 0 && !LogEnd.bEngineExited))
			{
				Why = FString::Printf(TEXT("did not complete successfully (commandlet result %d, process exit code %d)"), LogEnd.CommandletResult, Result.ExitCode);
			}
			else
			{
				const TArray<FString> LogProblems = FindLoadProblemsInLog(Result.LogPath, 1);
				if (!LogProblems.IsEmpty())
				{
					Why = LogProblems[0];
				}
			}
			for (int32 Index = 0; Why.IsEmpty() && Index < Files.Num(); ++Index)
			{
				FPackageReferences After;
				if (!ReadPackageReferences(Files[Index], PackageNames[Index], Redirects, After, Why)
					|| !CheckPreservedReferences(Before[Index], After, Why))
				{
					break;
				}
			}
			if (!Why.IsEmpty())
			{
				FString FailedResaveParkedDir;
				if (!RunBlocking([this, &Error, &MapName, &FailedResaveParkedDir]() { return CopyMapFiles(MapName, false, Error, &FailedResaveParkedDir); }))
				{
					bUnsafeToRelaunch = true;
					OutDetail = FString::Printf(TEXT("The resave of %s failed (%s), and restoring its snapshot failed: %s. The snapshot is in %s. Log: %s"),
						*MapName, *Why, *Error, *SnapshotDir, *Result.LogPath);
					return false;
				}
				// The parked files here were only the failed ResavePackages output we just rolled back; clean them up.
				if (!FailedResaveParkedDir.IsEmpty())
				{
					FString IgnoredCleanup;
					DeleteDirectory(FailedResaveParkedDir, IgnoredCleanup);
				}
			}
		}
		if (!Why.IsEmpty())
		{
			Result.bRestored = true;
			Report.Warnings.AddUnique(FString::Printf(TEXT("The resave of %s was not kept: %s"), *MapName, *Why)
				+ (Result.LogPath.IsEmpty() ? FString() : FString::Printf(TEXT(" Log: %s"), *Result.LogPath)));
		}
		Report.Maps.Add(Result);
		if (!SaveReport())
		{
			Report.Maps.Pop();
			OutDetail = FString::Printf(TEXT("Could not checkpoint %s. Its snapshot was kept."), *MapName);
			return false;
		}
		if (HasLinkedPathComponent(SnapshotDir, JobDir / TEXT("snapshots")))
		{
			OutDetail = FString::Printf(TEXT("The snapshot folder %s is a symbolic link or reparse point, so its markers were not changed."), *SnapshotDir);
			return false;
		}
		// Mark the snapshot committed before attempting deletion so a locked/leftover snapshot can never overwrite later edits on retry.
		const FString CompleteMarker = SnapshotDir / TEXT("complete.txt");
		const FString CommittedMarker = SnapshotDir / TEXT("committed.txt");
		if (FPaths::FileExists(CompleteMarker))
		{
			const bool bMarkedCommitted = WriteTextAtomically(CommittedMarker, MapName);
			const bool bDeletedComplete = IFileManager::Get().Delete(*CompleteMarker, false, true, true);
			if (!bMarkedCommitted && !bDeletedComplete)
			{
				OutDetail = FString::Printf(TEXT("Checkpointed %s, but could not invalidate its snapshot marker at %s. Remove that folder before retrying."), *MapName, *SnapshotDir);
				return false;
			}
		}
		// Only delete SnapshotDir once complete.txt is gone; otherwise recursive deletion could remove committed.txt
		// while leaving a locked complete.txt behind, reviving the snapshot as an interrupted run.
		if (!FPaths::FileExists(CompleteMarker))
		{
			if (Report.bActorIdentityRequested)
			{
				// Kept, as bytes only (it can no longer be restored over the resave), until Verify's actor identity check passes for this map.
				UE_LOG(LogAssetMover, Display, TEXT("Kept the snapshot folder %s until the actor identity check of %s passes."), *SnapshotDir, *MapName);
			}
			else if (!RemoveMapSnapshot(SnapshotDir, JobDir / TEXT("snapshots"), Error))
			{
				UE_LOG(LogAssetMover, Warning, TEXT("%s"), *Error);
			}
		}
		else
		{
			UE_LOG(LogAssetMover, Warning, TEXT("Kept committed snapshot folder %s because %s could not be deleted."), *SnapshotDir, *CompleteMarker);
		}
	}

	int32 Restored = 0;
	for (const FAssetMoverMapResult& Result : Report.Maps)
	{
		Restored += Result.bRestored ? 1 : 0;
	}
	OutDetail = FString::Printf(TEXT("%d maps resaved, %d put back as they were."), Report.Maps.Num() - Restored, Restored);
	return true;
}

FString FAssetMoverPipeline::GetMapSnapshotDir(const FString& DestinationMapName) const
{
	const FString Relative = DestinationMapName.Mid(Job.Destination.Len() + 1);
	const FString SnapshotsRoot = (JobDir.IsEmpty() ? GetJobDirectory(Job.JobId) : JobDir) / TEXT("snapshots");
	// One flat folder per map: '/' becomes '~', which no package path contains, so one map's snapshot never lies inside another's
	// (a map under a folder named MapFiles, ExternalActors or ExternalObjects would otherwise share the parent map's part folders).
	const FString Flat = SnapshotsRoot / Relative.Replace(TEXT("/"), TEXT("~"));
	// A snapshot taken by an earlier version keeps its nested folder until it is restored or removed.
	const FString Nested = SnapshotsRoot / Relative;
	if (!Relative.Contains(TEXT("/")) || Flat.Equals(Nested))
	{
		return Flat;
	}
	IFileManager& FileManager = IFileManager::Get();
	const bool bNestedSnapshot = FileManager.FileExists(*(Nested / TEXT("complete.txt"))) || FileManager.FileExists(*(Nested / TEXT("committed.txt")))
		|| FileManager.DirectoryExists(*(Nested / TEXT("MapFiles")));
	return bNestedSnapshot && !FileManager.DirectoryExists(*Flat) ? Nested : Flat;
}

bool FAssetMoverPipeline::CopyMapFiles(const FString& DestinationMapName, bool bToSnapshot, FString& OutError, FString* OutParkedDir) const
{
	const FString Relative = DestinationMapName.Mid(Job.Destination.Len() + 1);
	const FString SnapshotDir = GetMapSnapshotDir(DestinationMapName);
	const FString Marker = SnapshotDir / TEXT("complete.txt");
	const FString LiveMapDir = FPaths::GetPath(DestinationDir / Relative);
	const FString SnapshotMapDir = SnapshotDir / TEXT("MapFiles");
	const FString MapBaseName = FPaths::GetCleanFilename(Relative);
	const TPair<FString, FString> Folders[] =
	{
		{ DestinationActorsDir / Relative, SnapshotDir / TEXT("ExternalActors") },
		{ DestinationObjectsDir / Relative, SnapshotDir / TEXT("ExternalObjects") },
	};

	// The map package, companion files under the same base name, and (for snapshots taken by this version) sibling _BuiltData packages.
	auto FindMapFiles = [&MapBaseName](const FString& Directory, bool bIncludeBuiltData)
	{
		TArray<FString> Files;
		IFileManager::Get().FindFiles(Files, *(Directory / (MapBaseName + TEXT(".*"))), true, false);
		if (bIncludeBuiltData)
		{
			TArray<FString> BuiltData;
			IFileManager::Get().FindFiles(BuiltData, *(Directory / (MapBaseName + TEXT("_BuiltData.*"))), true, false);
			for (FString& File : BuiltData)
			{
				Files.AddUnique(MoveTemp(File));
			}
		}
		return Files;
	};

	if (bToSnapshot)
	{
		if (HasLinkedPathComponent(SnapshotDir, JobDir / TEXT("snapshots")))
		{
			OutError = FString::Printf(TEXT("the snapshot folder %s is a symbolic link or reparse point"), *SnapshotDir);
			return false;
		}
		// Remove any prior complete.txt BEFORE deleting SnapshotDir so a locked complete.txt can never outlive committed.txt.
		if (FPaths::FileExists(Marker) && !IFileManager::Get().Delete(*Marker, false, true, true))
		{
			OutError = FString::Printf(TEXT("could not clear prior snapshot marker %s"), *Marker);
			return false;
		}
		if (!RemoveMapSnapshot(SnapshotDir, JobDir / TEXT("snapshots"), OutError))
		{
			return false;
		}
		IFileManager::Get().MakeDirectory(*SnapshotMapDir, true);
		const TArray<FString> MapFiles = FindMapFiles(LiveMapDir, true);
		if (!MapFiles.Contains(MapBaseName + FPackageName::GetMapPackageExtension()))
		{
			OutError = FString::Printf(TEXT("%s is missing"), *(DestinationDir / Relative + FPackageName::GetMapPackageExtension()));
			return false;
		}
		for (const FString& File : MapFiles)
		{
			if (IFileManager::Get().Copy(*(SnapshotMapDir / File), *(LiveMapDir / File), true, true) != COPY_OK)
			{
				OutError = FString::Printf(TEXT("could not copy %s"), *(LiveMapDir / File));
				return false;
			}
		}
		for (const TPair<FString, FString>& Folder : Folders)
		{
			if (IFileManager::Get().DirectoryExists(*Folder.Key) && !CopyDirectory(Folder.Key, Folder.Value, OutError))
			{
				return false;
			}
		}
		// Written last: a snapshot without it is incomplete and is never restored.
		// Record builtdata=1 so restores distinguish modern snapshots from v0.1.0 snapshots that did not capture _BuiltData.
		// The file and folder inventory lets a restore refuse a snapshot that lost files after it was finished; each map file's MD5
		// also catches damage that keeps the size.
		FString MarkerBody = DestinationMapName + TEXT("\nbuiltdata=1\n");
		TArray<uint8> HashBuffer;
		HashBuffer.SetNumUninitialized(1024 * 1024); // an empty scratch buffer would make HashFile loop forever
		for (const FString& File : MapFiles)
		{
			const FString SnapshotFile = SnapshotMapDir / File;
			const FMD5Hash Hash = FMD5Hash::HashFile(*SnapshotFile, &HashBuffer);
			if (!Hash.IsValid())
			{
				OutError = FString::Printf(TEXT("could not hash %s"), *SnapshotFile);
				return false;
			}
			MarkerBody += FString::Printf(TEXT("file=%s|%lld|%s\n"), *File, IFileManager::Get().FileSize(*SnapshotFile), *LexToString(Hash));
		}
		for (const TPair<FString, FString>& Folder : Folders)
		{
			if (IFileManager::Get().DirectoryExists(*Folder.Value))
			{
				const FDirStats FolderStats = GetNonMetadataDirStats(Folder.Value);
				// The aggregate MD5 catches an actor or object package damaged in place, which keeps the count and size.
				FString FolderHash;
				if (!ComputeSnapshotFolderHash(Folder.Value, FolderHash))
				{
					OutError = FString::Printf(TEXT("could not hash the files in %s"), *Folder.Value);
					return false;
				}
				MarkerBody += FString::Printf(TEXT("folder=%s|%d|%lld|%s\n"), *FPaths::GetCleanFilename(Folder.Value), FolderStats.Files, FolderStats.Bytes, *FolderHash);
			}
		}
		return WriteTextAtomically(Marker, MarkerBody);
	}

	if (!FPaths::FileExists(Marker))
	{
		OutError = FString::Printf(TEXT("there is no finished snapshot in %s"), *SnapshotDir);
		return false;
	}
	FString MarkerText;
	if (!FFileHelper::LoadFileToString(MarkerText, *Marker))
	{
		OutError = FString::Printf(TEXT("could not read the snapshot marker %s"), *Marker);
		return false;
	}
	const bool bSnapshotIncludesBuiltData = MarkerText.Contains(TEXT("builtdata=1"));
	const TArray<FString> SnapshotFiles = FindMapFiles(SnapshotMapDir, bSnapshotIncludesBuiltData);
	if (!SnapshotFiles.Contains(MapBaseName + FPackageName::GetMapPackageExtension()))
	{
		OutError = FString::Printf(TEXT("The completed snapshot in %s is missing the map."), *SnapshotDir);
		return false;
	}
	// A snapshot whose marker lists its map files (file= lines) is restored only from what it lists: anything else in MapFiles
	// (for example an older _BuiltData package put there later), or an actor or object folder it has no folder= line for, was never
	// checked and must not be published.
	{
		TArray<FString> MarkerLines;
		MarkerText.ParseIntoArrayLines(MarkerLines);
		// Exact names: on a case-sensitive file system "demo.umap" next to a recorded "Demo.umap" is another, unchecked file.
		FExactStringSet RecordedFiles;
		FExactStringSet RecordedFolders;
		for (const FString& Line : MarkerLines)
		{
			const bool bFileLine = Line.StartsWith(TEXT("file="));
			if (bFileLine || Line.StartsWith(TEXT("folder=")))
			{
				const FString Fields = Line.Mid(bFileLine ? 5 : 7);
				FString Name;
				Fields.Split(TEXT("|"), &Name, nullptr);
				(bFileLine ? RecordedFiles : RecordedFolders).Add(Name.IsEmpty() ? Fields : Name);
			}
		}
		if (!RecordedFiles.IsEmpty())
		{
			for (const TCHAR* FolderName : { TEXT("ExternalActors"), TEXT("ExternalObjects") })
			{
				if (IFileManager::Get().DirectoryExists(*(SnapshotDir / FolderName)) && !RecordedFolders.Contains(FolderName))
				{
					OutError = FString::Printf(TEXT("The snapshot in %s is damaged (folder %s was not recorded when it was taken), so it was not restored and the live map files were left alone."),
						*SnapshotDir, FolderName);
					return false;
				}
			}
			for (const FString& File : SnapshotFiles)
			{
				if (!RecordedFiles.Contains(File))
				{
					OutError = FString::Printf(TEXT("The snapshot in %s is damaged (file %s was not recorded when it was taken), so it was not restored and the live map files were left alone."),
						*SnapshotDir, *File);
					return false;
				}
			}
		}
	}
	// Refuse a damaged or redirected snapshot before touching live files: restoring it would park the live copies and drop
	// whatever went missing, or publish files from somewhere else.
	{
		const FString SnapshotsRoot = JobDir / TEXT("snapshots");
		const FString SnapshotParts[] = { SnapshotMapDir, SnapshotDir / TEXT("ExternalActors"), SnapshotDir / TEXT("ExternalObjects") };
		for (const FString& Part : SnapshotParts)
		{
			if (!IFileManager::Get().DirectoryExists(*Part))
			{
				continue;
			}
			TArray<FString> PartFiles;
			if (HasLinkedPathComponent(Part, SnapshotsRoot) || !ListFilesWithoutLinks(Part, PartFiles))
			{
				OutError = FString::Printf(TEXT("The snapshot in %s contains a symbolic link or reparse point, so it was not restored and the live map files were left alone."), *SnapshotDir);
				return false;
			}
		}
		if (!VerifyMapSnapshotInventory(SnapshotDir, MarkerText, OutError))
		{
			return false;
		}
	}
	const FString RestoreInProgressPath = JobDir / TEXT("restore-in-progress.txt");
	const bool bWasAlreadyInProgress = IsMapRestoreUnfinished(JobDir);
	IFileManager::Get().Delete(*(JobDir / TEXT("restore-complete.txt")), false, true, true);
	if (FPaths::FileExists(JobDir / TEXT("restore-complete.txt")))
	{
		OutError = FString::Printf(TEXT("could not remove %s from an earlier restore"), *(JobDir / TEXT("restore-complete.txt")));
		return false;
	}
	if (!WriteTextAtomically(RestoreInProgressPath, DestinationMapName))
	{
		OutError = FString::Printf(TEXT("could not write restore marker %s"), *RestoreInProgressPath);
		return false;
	}

	auto MoveFileSafe = [](const FString& To, const FString& From) -> bool
	{
		IFileManager& FileMgr = IFileManager::Get();
#if PLATFORM_WINDOWS
		FileMgr.MakeDirectory(*FPaths::GetPath(To), true);
		auto MakeWinLongFile = [](const FString& Filename)
		{
			FString Path = FPaths::ConvertRelativePathToFull(Filename);
			FPaths::MakePlatformFilename(Path);
			if (!Path.StartsWith(TEXT("\\\\?\\")))
			{
				Path = CollapseDuplicateBackslashes(Path);
			}
			if (Path.StartsWith(TEXT("\\\\?\\")))
			{
				return Path;
			}
			return Path.StartsWith(TEXT("\\\\")) ? TEXT("\\\\?\\UNC\\") + Path.Mid(2) : TEXT("\\\\?\\") + Path;
		};
		const FString FromWin = MakeWinLongFile(From);
		const FString ToWin = MakeWinLongFile(To);
		if (MoveFileExW(*FromWin, *ToWin, MOVEFILE_REPLACE_EXISTING) != 0)
		{
			return true;
		}
#elif PLATFORM_UNIX || PLATFORM_MAC
		FileMgr.MakeDirectory(*FPaths::GetPath(To), true);
		if (std::rename(TCHAR_TO_UTF8(*From), TCHAR_TO_UTF8(*To)) == 0)
		{
			return true;
		}
#else
		if (FileMgr.Move(*To, *From, true, true, false, true))
		{
			return true;
		}
#endif
		const int64 SourceSize = FileMgr.FileSize(*From);
		if (SourceSize < 0)
		{
			return false;
		}
		if (FileMgr.Copy(*To, *From, true, true) != COPY_OK || FileMgr.FileSize(*To) != SourceSize)
		{
			FileMgr.Delete(*To, false, true, true);
			return false;
		}
		const FMD5Hash SourceHash = FMD5Hash::HashFile(*From);
		const FMD5Hash DestHash = FMD5Hash::HashFile(*To);
		if (!SourceHash.IsValid() || !DestHash.IsValid() || SourceHash != DestHash)
		{
			FileMgr.Delete(*To, false, true, true);
			return false;
		}
		return FileMgr.Delete(*From, false, true, true);
	};

	// Park the live map files and actor/object folders OUTSIDE SnapshotDir (under JobDir/parked/) so DeleteDirectory(SnapshotDir)
	// never deletes them. If restoring the snapshot fails partway through, attempt to move the parked live files back.
	const FString ParkedRoot = JobDir / TEXT("parked") / Relative / FGuid::NewGuid().ToString(EGuidFormats::Digits).Right(8);
	const FString ParkedMapDir = ParkedRoot / TEXT("MapFiles");
	TArray<FString> ParkedFiles;
	TArray<FString> CopiedSnapshotFiles;
	TArray<TPair<FString, FString>> ParkedFolders;
	TArray<FString> CopiedSnapshotFolders;

	auto PutParkedBack = [&](bool bForceIncomplete = false)
	{
		bool bPutBackIncomplete = bForceIncomplete;
		for (const FString& File : CopiedSnapshotFiles)
		{
			if (bWasAlreadyInProgress && !ParkedFiles.Contains(File))
			{
				continue;
			}
			const FString Target = LiveMapDir / File;
			if (IFileManager::Get().FileExists(*Target) && !IFileManager::Get().Delete(*Target, false, true, true))
			{
				bPutBackIncomplete = true;
			}
		}
		for (const FString& File : ParkedFiles)
		{
			if (!MoveFileSafe(LiveMapDir / File, ParkedMapDir / File))
			{
				bPutBackIncomplete = true;
			}
		}
		for (const FString& CopiedFolder : CopiedSnapshotFolders)
		{
			FString Ignored;
			if (IFileManager::Get().DirectoryExists(*CopiedFolder) && !DeleteDirectory(CopiedFolder, Ignored))
			{
				bPutBackIncomplete = true;
			}
		}
		for (const TPair<FString, FString>& Pair : ParkedFolders)
		{
			if (IFileManager::Get().DirectoryExists(*Pair.Value))
			{
				FString Ignored;
				if ((IFileManager::Get().DirectoryExists(*Pair.Key) && !DeleteDirectory(Pair.Key, Ignored))
					|| !MoveDirectory(Pair.Value, Pair.Key, Ignored))
				{
					bPutBackIncomplete = true;
				}
			}
			else if (!IFileManager::Get().DirectoryExists(*Pair.Key))
			{
				bPutBackIncomplete = true;
			}
		}
		if (bPutBackIncomplete)
		{
			OutError += FString::Printf(TEXT(" (warning: some files could not be put back automatically and remain in %s)"), *ParkedRoot);
		}
		else if (!bWasAlreadyInProgress)
		{
			IFileManager::Get().Delete(*RestoreInProgressPath, false, true, true);
		}
		if (bWasAlreadyInProgress)
		{
			OutError += FString::Printf(TEXT(" (earlier parked files from an interrupted restore may exist in %s)"), *(JobDir / TEXT("parked") / Relative));
		}
	};

	for (const FString& File : FindMapFiles(LiveMapDir, bSnapshotIncludesBuiltData))
	{
		IFileManager::Get().MakeDirectory(*ParkedMapDir, true);
		if (!MoveFileSafe(ParkedMapDir / File, LiveMapDir / File))
		{
			OutError = FString::Printf(TEXT("could not set aside %s before restoring snapshot (previous live files in %s)"), *(LiveMapDir / File), *ParkedRoot);
			PutParkedBack();
			return false;
		}
		ParkedFiles.Add(File);
	}
	for (const FString& File : SnapshotFiles)
	{
		if (IFileManager::Get().Copy(*(LiveMapDir / File), *(SnapshotMapDir / File), true, true) != COPY_OK)
		{
			OutError = FString::Printf(TEXT("could not copy %s back (previous live files were kept in %s)"), *(SnapshotMapDir / File), *ParkedRoot);
			if (bWasAlreadyInProgress && !ParkedFiles.Contains(File))
			{
				IFileManager::Get().Delete(*(LiveMapDir / File), false, true, true);
			}
			else
			{
				CopiedSnapshotFiles.Add(File);
			}
			PutParkedBack();
			return false;
		}
		CopiedSnapshotFiles.Add(File);
	}
	for (const TPair<FString, FString>& Folder : Folders)
	{
		if (IFileManager::Get().DirectoryExists(*Folder.Key))
		{
			const FString ParkedFolder = ParkedRoot / FPaths::GetCleanFilename(Folder.Value);
			if (!MoveDirectory(Folder.Key, ParkedFolder, OutError))
			{
				const bool bLiveFolderExists = IFileManager::Get().DirectoryExists(*Folder.Key);
				const bool bParkedExists = IFileManager::Get().DirectoryExists(*ParkedFolder);
				FString IgnoredCleanup;
				if (bLiveFolderExists)
				{
					DeleteDirectory(ParkedFolder, IgnoredCleanup);
					DeleteDirectory(ParkedFolder + TEXT(".assetmover-copy"), IgnoredCleanup);
					IFileManager::Get().Delete(*(ParkedFolder + TEXT(".assetmover-publish")), false, true, true);
					OutError += FString::Printf(TEXT(" (live folder %s was kept intact)"), *Folder.Key);
					PutParkedBack(false);
					return false;
				}
				if (!CleanupDirectoryMoveArtifacts(Folder.Key, ParkedFolder, IgnoredCleanup))
				{
					DeleteDirectory(ParkedFolder + TEXT(".assetmover-copy"), IgnoredCleanup);
					IFileManager::Get().Delete(*(ParkedFolder + TEXT(".assetmover-publish")), false, true, true);
				}
				if (bParkedExists)
				{
					ParkedFolders.Add({ Folder.Key, ParkedFolder });
				}
				// If the live folder was retired or removed without a published parked copy, keep restore-in-progress.txt.
				const bool bLiveFolderMissing = !bParkedExists;
				OutError += FString::Printf(TEXT(" (previous live files were kept in %s)"), *ParkedRoot);
				PutParkedBack(bLiveFolderMissing);
				return false;
			}
			ParkedFolders.Add({ Folder.Key, ParkedFolder });
		}
		if (IFileManager::Get().DirectoryExists(*Folder.Value))
		{
			if (!CopyDirectory(Folder.Value, Folder.Key, OutError))
			{
				OutError += FString::Printf(TEXT(" (previous live files were kept in %s)"), *ParkedRoot);
				CopiedSnapshotFolders.Add(Folder.Key);
				PutParkedBack();
				return false;
			}
			CopiedSnapshotFolders.Add(Folder.Key);
		}
	}
	if (!IFileManager::Get().Delete(*RestoreInProgressPath, false, true, true) && FPaths::FileExists(RestoreInProgressPath))
	{
		// The restore finished: record that beside the marker so it does not block relaunch (IsMapRestoreUnfinished).
		const FString CompletePath = JobDir / TEXT("restore-complete.txt");
		if (WriteTextAtomically(CompletePath, DestinationMapName))
		{
			UE_LOG(LogAssetMover, Warning, TEXT("Restored snapshot of %s, but could not remove %s; recorded the finished restore in %s."),
				*DestinationMapName, *RestoreInProgressPath, *CompletePath);
		}
		else
		{
			UE_LOG(LogAssetMover, Warning, TEXT("Restored snapshot of %s, but could not remove %s or record that it finished."), *DestinationMapName, *RestoreInProgressPath);
		}
	}
	if (OutParkedDir && (!ParkedFiles.IsEmpty() || !ParkedFolders.IsEmpty()))
	{
		*OutParkedDir = ParkedRoot;
	}
	return true;
}

bool FAssetMoverPipeline::StageVerify(FString& OutDetail, bool& bOutSkipped)
{
	Report.VerifyProblems.Reset();
	int32 Verified = 0;

	auto Collect = [this, &Verified](const FAssetMoverWorkerReport& WorkerReport)
	{
		for (const FAssetMoverWorkerItem& Item : WorkerReport.Items)
		{
			if (Item.Result == TEXT("loaded"))
			{
				++Verified;
			}
			else
			{
				Report.VerifyProblems.AddUnique(DescribeItem(Item));
			}
		}
	};

	TArray<FString> Assets = GetOrderedPackages(false, false);
	Assets.Append(GetOrderedPackages(false, true));
	Assets.RemoveAll([this](const FString& Name) { return Report.VerifyCrashedPackages.Contains(Name); });
	if (!Assets.IsEmpty())
	{
		FAssetMoverWorkerReport WorkerReport;
		WorkerMessage = TEXT("Checking that assets load");
		if (!RunWorkerPasses(TEXT("verify-assets"), TEXT("verify"), Assets, FString(), WorkerReport))
		{
			OutDetail = Report.Errors.IsEmpty() ? FString(TEXT("The verify worker stopped unexpectedly.")) : Report.Errors.Last();
			return false;
		}
		Collect(WorkerReport);
	}
	TArray<FString> Maps = GetOrderedPackages(true, false);
	Maps.RemoveAll([this](const FString& Name) { return Report.VerifyCrashedPackages.Contains(Name); });
	for (int32 Start = 0; Start < Maps.Num(); Start += Options.VerifyProcesses)
	{
		const int32 End = FMath::Min(Maps.Num(), Start + Options.VerifyProcesses);
		SetProgress(Start, Maps.Num(), Maps[Start], End - Start == 1
			? FString::Printf(TEXT("Checking %s and its actors (map %d of %d)"), *FPackageName::GetShortName(Maps[Start]), Start + 1, Maps.Num())
			: FString::Printf(TEXT("Checking maps %d to %d of %d and their actors"), Start + 1, End, Maps.Num()));
		TArray<TFuture<TOptional<FAssetMoverWorkerReport>>> Workers;
		for (int32 Index = Start; Index < End; ++Index)
		{
			Workers.Add(Async(EAsyncExecution::Thread, [this, MapName = Maps[Index]]() -> TOptional<FAssetMoverWorkerReport>
			{
				FAssetMoverWorkerReport WorkerReport;
				if (!RunWorker(TEXT("verify-map-") + FPackageName::GetShortName(MapName), TEXT("verify"), { MapName }, WorkerReport))
				{
					return {};
				}
				return MoveTemp(WorkerReport);
			}));
		}
		bool bAllFinished = true;
		for (TFuture<TOptional<FAssetMoverWorkerReport>>& Worker : Workers)
		{
			// The workers run on their own threads; this one keeps the window drawing.
			while (!Worker.WaitFor(FTimespan::FromMilliseconds(30)))
			{
				Pump();
			}
			TOptional<FAssetMoverWorkerReport> Result = Worker.Get();
			if (Result.IsSet())
			{
				Collect(Result.GetValue());
			}
			else
			{
				bAllFinished = false;
			}
		}
		if (!bAllFinished)
		{
			OutDetail = TEXT("A map verify worker stopped unexpectedly. See this job's worker logs.");
			return false;
		}
	}
	Report.VerifiedPackages = Verified;

	// Each map's actors compared by GUID with the inventory taken before the move; map snapshots are kept until this passes.
	if (Report.bActorIdentityRequested)
	{
		VerifyActorIdentity();
	}

	// Text left in files that a resave does not rewrite (import source paths, struct defaults). The redirect covers it.
	SetProgress(0, 0, FString(), TEXT("Looking for files that still mention the old path"));
	int32 OldPathFiles = 0;
	TArray<FString> OldPathSamples;
	TArray<FString> ScanProblems;
	const FTextSearch OldPathSearch(Job.Source + TEXT("/"));
	const TArray<FString> ScanDirs = { DestinationDir, DestinationActorsDir, DestinationObjectsDir };
	RunBlocking([&OldPathFiles, &OldPathSamples, &ScanProblems, &OldPathSearch, &ScanDirs]()
	{
		for (const FString& Directory : ScanDirs)
		{
			if (!IFileManager::Get().DirectoryExists(*Directory))
			{
				continue;
			}
			TArray<FString> Files;
			IFileManager::Get().FindFilesRecursive(Files, *Directory, TEXT("*"), true, false);
			for (const FString& File : Files)
			{
				if (!IsScannedForOldPaths(File))
				{
					continue;
				}
				bool bFound = false;
				if (!OldPathSearch.SearchFile(File, bFound))
				{
					ScanProblems.AddUnique(FString::Printf(TEXT("Could not scan %s for old paths."), *File));
				}
				if (bFound)
				{
					++OldPathFiles;
					if (OldPathSamples.Num() < 20)
					{
						OldPathSamples.Add(File);
					}
				}
			}
		}
		return true;
	});
	for (const FString& Problem : ScanProblems)
	{
		Report.VerifyProblems.AddUnique(Problem);
	}
	Report.OldPathFiles = OldPathFiles;
	Report.OldPathSamples = MoveTemp(OldPathSamples);

	if (DirectoryHasFiles(SourceDir))
	{
		Report.Warnings.AddUnique(FString::Printf(TEXT("Files exist at the old folder %s again. With the redirect in place they cannot load under their own names; move them with Asset Mover (Replace) or delete them."), *SourceDir));
	}

	const FDirStats Actors = GetDirStats(DestinationActorsDir);
	const FDirStats Objects = GetDirStats(DestinationObjectsDir);
	if (Actors.Files != Inventory.ExternalActorFiles || Objects.Files != Inventory.ExternalObjectFiles)
	{
		Report.Warnings.AddUnique(FString::Printf(TEXT("Actor/object file counts changed: %d/%d now, %d/%d before the move."),
			Actors.Files, Objects.Files, Inventory.ExternalActorFiles, Inventory.ExternalObjectFiles));
	}

	OutDetail = FString::Printf(TEXT("%d packages load cleanly, %d with problems; %d files still mention the old path as text."),
		Verified, Report.VerifyProblems.Num(), Report.OldPathFiles);
	return true;
}

FAssetMoverPipeline::EChildResult FAssetMoverPipeline::RunChild(const FString& Label, const FString& Arguments, int32& OutExitCode,
	FString& OutLogPath, FString& OutTimeoutReason, const FString& ProgressPath)
{
	OutLogPath = JobDir / TEXT("logs") / (Label + TEXT("-") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Right(12) + TEXT(".log"));
	const FString Executable = FPlatformProcess::ExecutablePath();
	FString Parameters = FString::Printf(TEXT("\"%s\" %s -unattended -nopause -nosplash -NoSound -SCCProvider=None -AssetMoverChild -ABSLOG=\"%s\""),
		*GetProjectFileFull(), *Arguments, *OutLogPath);
	for (const TCHAR* Flag : { TEXT("nullrhi"), TEXT("nosteam") })
	{
		if (FParse::Param(FCommandLine::Get(), Flag))
		{
			Parameters += FString(TEXT(" -")) + Flag;
		}
	}

	uint32 ProcessId = 0;
	FProcHandle Process = FPlatformProcess::CreateProc(*Executable, *Parameters, !PLATFORM_WINDOWS, true, true, &ProcessId, 0, nullptr, nullptr);
	if (!Process.IsValid())
	{
		UE_LOG(LogAssetMover, Error, TEXT("[%s] could not start %s"), *Label, *Executable);
		return EChildResult::Failed;
	}
	if (!RecordActiveChild(JobDir, ProcessId, FPaths::GetCleanFilename(Executable), Label))
	{
		UE_LOG(LogAssetMover, Error, TEXT("[%s] could not record active child process %u; terminating it before it can write."), *Label, ProcessId);
		FPlatformProcess::TerminateProc(Process, true);
		const double StopStart = FPlatformTime::Seconds();
		while (FPlatformProcess::IsProcRunning(Process) && FPlatformTime::Seconds() - StopStart < 5.0)
		{
			FPlatformProcess::Sleep(0.05f);
		}
#if PLATFORM_LINUX
		if (FPlatformProcess::IsProcRunning(Process))
		{
			kill(static_cast<pid_t>(ProcessId), SIGKILL);
			const double KillStart = FPlatformTime::Seconds();
			while (FPlatformProcess::IsProcRunning(Process) && FPlatformTime::Seconds() - KillStart < 5.0)
			{
				FPlatformProcess::Sleep(0.05f);
			}
		}
#endif
		if (GetProcessState(Process) == EProcessState::Running)
		{
			bChildStillRunning.Store(true);
		}
		FPlatformProcess::CloseProc(Process);
		return EChildResult::Failed;
	}

	return WaitForChild(Process, ProcessId, Label, OutLogPath, ProgressPath, Options.WorkerStallMinutes * 60.0, OutExitCode, OutTimeoutReason);
}

FAssetMoverPipeline::EChildResult FAssetMoverPipeline::WaitForChild(FProcHandle& Process, uint32 ProcessId, const FString& Label,
	const FString& ChildLogPath, const FString& ProgressPath, double StallSeconds, int32& OutExitCode, FString& OutTimeoutReason)
{
	// Compiling shaders or loading one map can take several idle intervals. A repeated
	// warning must still time out even if it keeps the log growing indefinitely.
	const double LogOnlyLimit = 4.0 * StallSeconds;
	OutTimeoutReason.Reset();
	UE_LOG(LogAssetMover, Display, TEXT("[%s] running in process %u (idle limit %.1f s, log alone %.1f s, log: %s)"),
		*Label, ProcessId, StallSeconds, LogOnlyLimit, *ChildLogPath);
	const double Start = FPlatformTime::Seconds();
	// Purely observational: this entry is read by progress.json and the progress window, and never feeds back into the limits below.
	ON_SCOPE_EXIT
	{
		RemoveWorkerDiagnostics(ProcessId);
	};
	double LastLog = 0.0;
	double LastLogFileCheck = 0.0;
	// On some machines a child finishes its work and shuts the engine down, then its process never ends (see
	// EProcessState::Exiting). Once it has set its exit code, or written the last line of its log, it is given
	// ProcessExitGraceSeconds to end by itself, then ended.
	double FinishedAt = -1.0;
	const TCHAR* FinishedSign = TEXT("");
	bool bEndedHere = false;
	bool bTimedOut = false;
	double LastActivity = 0.0;
	double LastPackageProgress = 0.0;
	double LastLogGrowth = 0.0;
	double LastDiagnostics = -1.0;
	int64 LogBytes = 0;
	int64 ProgressBytes = 0;
	// Map verification runs several children from worker threads; only the game thread reports progress and draws.
	const bool bShowProgress = IsInGameThread();
	double LastProgressRead = 0.0;
	int32 LastStarted = -1;
	if (bShowProgress && !ProgressPath.IsEmpty())
	{
		SetProgress(0, WorkerTotal, FString(), FString::Printf(TEXT("%s: starting a worker process"), *WorkerMessage));
	}
	while (FPlatformProcess::IsProcRunning(Process))
	{
		FPlatformProcess::Sleep(0.05f);
		if (bShowProgress)
		{
			Pump();
		}
		const double Elapsed = FPlatformTime::Seconds() - Start;
		const bool bCheckDeadline = Elapsed - LastActivity >= StallSeconds || Elapsed - LastPackageProgress >= LogOnlyLimit;
		if (FinishedAt < 0.0)
		{
			const EProcessState State = GetProcessState(Process);
			if (State == EProcessState::Gone)
			{
				break;
			}
			if (State == EProcessState::Exiting)
			{
				FinishedAt = Elapsed;
				FinishedSign = TEXT("it set its exit code");
			}
			else if (Elapsed - LastLogFileCheck >= 5.0 || bCheckDeadline)
			{
				LastLogFileCheck = Elapsed;
				if (HasLogClosed(ChildLogPath))
				{
					FinishedAt = Elapsed;
					FinishedSign = TEXT("its log is closed");
				}
			}
		}
		else if (Elapsed - FinishedAt >= ProcessExitGraceSeconds)
		{
			bEndedHere = true;
			break;
		}
		if (Elapsed - LastLog >= 30.0)
		{
			UE_LOG(LogAssetMover, Display, TEXT("[%s] still running (%.0f s)"), *Label, Elapsed);
			LastLog = Elapsed;
		}

		// Each child has its own files, including on parallel verify threads. Unreal's
		// standalone ResavePackages writes only a log, with no START/DONE records.
		if (FinishedAt < 0.0 && (Elapsed - LastProgressRead >= 0.5 || bCheckDeadline))
		{
			LastProgressRead = Elapsed;
			const int64 CurrentLogBytes = IFileManager::Get().FileSize(*ChildLogPath);
			if (CurrentLogBytes > LogBytes)
			{
				LogBytes = CurrentLogBytes;
				LastActivity = Elapsed;
				LastLogGrowth = Elapsed;
			}
			if (Elapsed - LastDiagnostics >= 1.0)
			{
				LastDiagnostics = Elapsed;
				UpdateWorkerDiagnostics(AssetMover::Diagnostics::Make(Label, ProcessId, Elapsed, Elapsed - LastPackageProgress, Elapsed - LastLogGrowth,
					StallSeconds, LogOnlyLimit, ChildLogPath));
			}
			const int64 Bytes = ProgressPath.IsEmpty() ? 0 : IFileManager::Get().FileSize(*ProgressPath);
			if (Bytes <= ProgressBytes)
			{
				const bool bIdle = Elapsed - LastActivity >= StallSeconds;
				if (bIdle || Elapsed - LastPackageProgress >= LogOnlyLimit)
				{
					OutTimeoutReason = AssetMover::Text::WorkerTimeout(Label, ChildLogPath, bIdle ? StallSeconds : LogOnlyLimit, !bIdle);
					bTimedOut = true;
					break;
				}
				continue;
			}
			ProgressBytes = Bytes;
			LastPackageProgress = Elapsed;
			LastActivity = Elapsed;
			if (!bShowProgress)
			{
				continue;
			}
			TArray<FString> Lines;
			if (FFileHelper::LoadFileToStringArray(Lines, *ProgressPath))
			{
				int32 Started = 0;
				FString Current;
				for (const FString& Line : Lines)
				{
					if (Line.StartsWith(TEXT("START ")))
					{
						++Started;
						Current = Line.Mid(6).TrimStartAndEnd();
					}
				}
				if (Started != LastStarted)
				{
					LastStarted = Started;
					const int32 Done = FMath::Max(0, Started - 1);
					SetProgress(Done, WorkerTotal, Current, FString::Printf(TEXT("%s: %s of %s"), *WorkerMessage,
						*FText::AsNumber(FMath::Min(Done + 1, WorkerTotal)).ToString(), *FText::AsNumber(WorkerTotal).ToString()));
				}
			}
		}
	}

	// Read before any TerminateProc, which would replace a missing exit code with 0.
	OutExitCode = -1;
	if (!bTimedOut && !FPlatformProcess::GetProcReturnCode(Process, &OutExitCode))
	{
		// Only when its log closed but it never set an exit code: use what the commandlet returned, if the log says.
		const FChildLogEnd LogEnd = ReadChildLogEnd(ChildLogPath);
		OutExitCode = LogEnd.bCommandletFinished ? LogEnd.CommandletResult : -1;
	}
	if (bTimedOut || bEndedHere)
	{
		if (bTimedOut)
		{
			UE_LOG(LogAssetMover, Warning, TEXT("%s Stopping process %u."), *OutTimeoutReason, ProcessId);
		}
		else
		{
			UE_LOG(LogAssetMover, Warning, TEXT("[%s] finished (%s) but its process had not ended %.0f s later; ending it and keeping exit code %d."),
				*Label, FinishedSign, ProcessExitGraceSeconds, OutExitCode);
		}
#if PLATFORM_LINUX || PLATFORM_MAC
		// Unreal handles SIGTERM. It can wake a stalled worker and let it finish a save,
		// discard the snapshot marker and start another package during shutdown.
		if (bTimedOut && ProcessId != 0)
		{
			kill(static_cast<pid_t>(ProcessId), SIGKILL);
		}
		else
#endif
		{
			FPlatformProcess::TerminateProc(Process);
		}
		const double TerminatedAt = FPlatformTime::Seconds();
		while (FPlatformProcess::IsProcRunning(Process) && FPlatformTime::Seconds() - TerminatedAt < 5.0)
		{
			FPlatformProcess::Sleep(0.1f);
		}
#if PLATFORM_LINUX
		if (FPlatformProcess::IsProcRunning(Process))
		{
			kill(static_cast<pid_t>(ProcessId), SIGKILL);
			const double KilledAt = FPlatformTime::Seconds();
			while (FPlatformProcess::IsProcRunning(Process) && FPlatformTime::Seconds() - KilledAt < 5.0)
			{
				FPlatformProcess::Sleep(0.1f);
			}
		}
#endif
		if (GetProcessState(Process) == EProcessState::Running)
		{
			bChildStillRunning.Store(true);
			FPlatformProcess::CloseProc(Process);
			UE_LOG(LogAssetMover, Error, TEXT("[%s] process %u did not stop; no files will be restored while it can still write."), *Label, ProcessId);
			return EChildResult::Failed;
		}
	}
	ClearActiveChild(JobDir, ProcessId);
	FPlatformProcess::CloseProc(Process);
	UE_LOG(LogAssetMover, Display, TEXT("[%s] finished with exit code %d after %.0f s"), *Label, OutExitCode, FPlatformTime::Seconds() - Start);
	return bTimedOut ? EChildResult::TimedOut : EChildResult::Completed;
}

bool FAssetMoverPipeline::RunWorker(const FString& Label, const FString& Mode, const TArray<FString>& Packages, FAssetMoverWorkerReport& OutReport,
	const FString& ExtraArguments)
{
	const FString ListDir = JobDir / TEXT("lists");
	const FString Attempt = Label + TEXT("-") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Right(12);
	const FString ListPath = ListDir / (Attempt + TEXT(".txt"));
	const FString ProgressPath = ListDir / (Attempt + TEXT(".progress"));
	const FString WorkerReportPath = ListDir / (Attempt + TEXT("-report.json"));
	const FString Snapshot = JobDir / TEXT("package-snapshot");
	const bool bSaving = Mode != TEXT("verify") && Mode != TEXT("actors");
	auto AddError = [this](FString Message)
	{
		FScopeLock Lock(&WorkerFailureMutex);
		Report.Errors.Add(MoveTemp(Message));
	};
	FString Error;
	const TArray<FString> SaveRoots = { DestinationDir, DestinationActorsDir, DestinationObjectsDir };
	IFileManager::Get().MakeDirectory(*ListDir, true);
	if (bSaving && !RecoverPackageSnapshot(Snapshot, SaveRoots, Error))
	{
		AddError(Error);
		return false;
	}
	if (!FFileHelper::SaveStringArrayToFile(Packages, *ListPath))
	{
		AddError(FString::Printf(TEXT("Could not write the worker list %s."), *ListPath));
		return false;
	}

	const FString Arguments = FString::Printf(TEXT("-run=AssetMover -Worker=%s -List=\"%s\" -Report=\"%s\" -Progress=\"%s\" -ScanRoot=%s -Snapshot=\"%s\""),
		*Mode, *ListPath, *WorkerReportPath, *ProgressPath, *Job.Destination, *Snapshot) + ExtraArguments;
	int32 ExitCode = 0;
	FString ChildLogPath;
	const bool bShowProgress = IsInGameThread();
	if (bShowProgress)
	{
		WorkerTotal = Packages.Num();
		if (WorkerMessage.IsEmpty())
		{
			WorkerMessage = AssetMover::Text::GetStageLabel(Progress.Stage);
		}
	}
	FString TimeoutReason;
	const EChildResult ChildResult = RunChild(Label, Arguments, ExitCode, ChildLogPath, TimeoutReason, ProgressPath);
	if (bShowProgress)
	{
		WorkerTotal = 0;
	}
	if (ChildResult == EChildResult::TimedOut)
	{
		// Do not accept even a complete-looking report or touch an interrupted save.
		// Resume restores the snapshot before launching another saving worker.
		AddError(MoveTemp(TimeoutReason));
		return false;
	}
	if (ChildResult == EChildResult::Failed)
	{
		AddError(FString::Printf(TEXT("Could not complete the %s worker."), *Label));
		return false;
	}
	if (LoadJson(OutReport, WorkerReportPath) && OutReport.Mode == Mode
		&& (OutReport.Items.Num() == Packages.Num()
			|| (Mode == TEXT("rehome") && OutReport.Items.Num() == 1
				&& (OutReport.Items[0].Result == TEXT("load_failed") || OutReport.Items[0].Result == TEXT("skipped_errors")))))
	{
		bool bMatching = true;
		for (int32 Index = 0; Index < OutReport.Items.Num(); ++Index)
		{
			bMatching &= Packages[Index] == OutReport.Items[Index].PackageName;
		}
		if (bMatching)
		{
			return true;
		}
	}

	const bool bRecovered = bSaving && FPaths::FileExists(Snapshot / TEXT("filename.txt"));
	if (bRecovered && !RecoverPackageSnapshot(Snapshot, SaveRoots, Error))
	{
		AddError(Error);
		return false;
	}
	FString Crashed;
	TArray<FString> ProgressLines;
	if (FFileHelper::LoadFileToStringArray(ProgressLines, *ProgressPath))
	{
		for (int32 Index = ProgressLines.Num() - 1; Index >= 0; --Index)
		{
			if (ProgressLines[Index].StartsWith(TEXT("DONE ")))
			{
				break;
			}
			if (ProgressLines[Index].StartsWith(TEXT("START ")))
			{
				Crashed = ProgressLines[Index].Mid(6).TrimStartAndEnd();
				break;
			}
		}
	}
	FScopeLock Lock(&WorkerFailureMutex);
	if (!Crashed.IsEmpty())
	{
		const FString FirstPackage = Packages.IsEmpty() ? FString() : Packages[0];
		if (!Retry::ShouldRecordCrash(Mode, Crashed, FirstPackage))
		{
			Report.Warnings.AddUnique(FString::Printf(TEXT("%s crashed the %s worker while loading; it was not skipped and will be tried again on resume."), *Crashed, *Mode));
		}
		else if (bSaving)
		{
			Report.CrashedPackages.AddUnique(Crashed);
			Report.Warnings.AddUnique(FString::Printf(TEXT("%s crashed a worker%s; it is left out of later stages until retried."),
				*Crashed, bRecovered ? TEXT(" and its package snapshot was restored") : TEXT("")));
		}
		else
		{
			Report.VerifyCrashedPackages.AddUnique(Crashed);
			Report.Warnings.AddUnique(FString::Printf(TEXT("%s crashed the verify worker; verification is incomplete for this package until retried."), *Crashed));
		}
	}
	Report.Errors.Add(FString::Printf(TEXT("The %s worker stopped without a report (exit code %d)%s. Run the job again to continue without that package. Log: %s"),
		*Label, ExitCode, Crashed.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(" while loading %s"), *Crashed), *ChildLogPath));
	return false;
}

bool FAssetMoverPipeline::SaveReport()
{
	Report.UpdatedUtc = UtcNow();
	if (!SaveJson(Report, JobDir / TEXT("report.json")))
	{
		UE_LOG(LogAssetMover, Warning, TEXT("Could not write %s."), *(JobDir / TEXT("report.json")));
		return false;
	}
	return true;
}

bool FAssetMoverPipeline::RunWorkerPasses(const FString& Label, const FString& Mode, const TArray<FString>& Packages, const FString& MapName, FAssetMoverWorkerReport& OutReport)
{
	OutReport = FAssetMoverWorkerReport();
	OutReport.Mode = Mode;
	TArray<FString> Pending = Packages;
	for (int32 Pass = 1; !Pending.IsEmpty(); ++Pass)
	{
		TArray<FString> List;
		if (!MapName.IsEmpty())
		{
			List.Add(MapName);
		}
		List.Append(Pending);

		FAssetMoverWorkerReport PassReport;
		if (!RunWorker(Pass == 1 ? Label : FString::Printf(TEXT("%s-pass%d"), *Label, Pass), Mode, List, PassReport))
		{
			return false;
		}

		TArray<FString> Deferred;
		for (FAssetMoverWorkerItem& Item : PassReport.Items)
		{
			if (Item.Result == TEXT("deferred"))
			{
				Deferred.Add(Item.PackageName);
			}
			else if (Item.PackageName != MapName || Pass == 1)
			{
				OutReport.Items.Add(MoveTemp(Item));
			}
		}

		// The first package of a pass loads in a fresh process and is never deferred, so each pass makes progress;
		// this guards against a worker that defers everything anyway.
		if (Deferred.Num() >= Pending.Num())
		{
			for (const FString& PackageName : Deferred)
			{
				FAssetMoverWorkerItem& Item = OutReport.Items.AddDefaulted_GetRef();
				Item.PackageName = PackageName;
				Item.Result = TEXT("skipped_errors");
				Item.Messages.Add(TEXT("A package it depends on logged problems in every attempt."));
			}
			break;
		}
		Pending = MoveTemp(Deferred);
	}
	return true;
}

bool FAssetMoverPipeline::Finish(const FString& Status)
{
	Report.Status = Status;
	if (Status == StatusSucceeded || Status == StatusWithWarnings)
	{
		Report.RetryPackages.Reset();
		Report.RetryActorMap.Reset();
		Report.RetryActorPackages.Reset();
		// The final resaves are done: this is what the destination holds when the pack is left alone.
		// Retries skip this so edits made after the original move are not recorded as the pack's own files.
		if (Baseline::ShouldRecordOnFinish(Options.bRetry || Options.bRetryActors, Options.bRollback))
		{
			RecordBaseline();
		}
	}
	else if (Status == TEXT("rolled_back"))
	{
		RestoreBaselineAfterRollback();
	}
	// A rollback refused or stopped before it changed anything saves the move's own report instead, before the observer is shown
	// the refusal: a process that ends while the window is open then leaves the move's state, not the refusal, on disk.
	FAssetMoverReport KeptReport;
	const bool bKeepMoveState = Options.bRollback && Status != TEXT("rolled_back") && BuildReportAfterRefusedRollback(KeptReport);
	bool bSaved = false;
	if (bKeepMoveState)
	{
		Swap(Report, KeptReport);
		bSaved = SaveReport();
		if (bSaved)
		{
			WriteSummary();
		}
		Swap(Report, KeptReport); // this run's refusal, for the progress file, the log and the observer
	}
	else
	{
		bSaved = SaveReport();
		if (bSaved)
		{
			WriteSummary();
		}
	}
	Progress.Status = Status;
	Progress.Message = AssetMover::Text::GetHeadline(Report);
	if (Status == StatusSucceeded || Status == StatusWithWarnings || Status == TEXT("rolled_back"))
	{
		Progress.Overall = 1.f;
	}
	WriteProgress(true);

	if (!bSaved)
	{
		UE_LOG(LogAssetMover, Error, TEXT("Could not commit the final status of %s."), *Job.JobId);
	}
	else if (Status == StatusSucceeded || Status == StatusWithWarnings || Status == TEXT("dry_run") || Status == TEXT("rolled_back"))
	{
		UE_LOG(LogAssetMover, Display, TEXT("Asset Mover job %s %s. Report: %s"), *Job.JobId, *Status, *(JobDir / TEXT("report.md")));
	}
	else
	{
		UE_LOG(LogAssetMover, Error, TEXT("Asset Mover job %s %s. Report: %s"), *Job.JobId, *Status, *(JobDir / TEXT("report.md")));
		for (const FString& Error : Report.Errors)
		{
			UE_LOG(LogAssetMover, Error, TEXT("  %s"), *Error);
		}
	}

	ShowFinishedToObserver();
	if (bKeepMoveState)
	{
		Report = MoveTemp(KeptReport);
	}
	if (Options.bRollback && bSaved)
	{
		// The saved report is final for this attempt (the move's own state, or the rollback's result).
		IFileManager::Get().Delete(*(JobDir / TEXT("rollback-before.json")), false, true, true);
	}
	// Resume and Restore start a new run, which reopens the editor when it ends.
	if (bSaved && FollowUp == EAssetMoverFollowUp::None)
	{
		RelaunchEditorIfRequested();
	}
	return bSaved;
}

bool FAssetMoverPipeline::IsLegacyClearUntouched()
{
	const FAssetMoverStage* ClearStage = Report.Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("ClearDestination"); });
	if (!ClearStage || !ClearStage->StartedUtc.IsEmpty() || ClearStage->Status == TEXT("done") || FPaths::FileExists(JobDir / TEXT("clear-started.txt"))
		|| !IsStageDone(TEXT("Backup")) || Report.BackupDir.IsEmpty() || DestinationDir.IsEmpty())
	{
		return false;
	}
	const TPair<FString, FString> Pairs[] =
	{
		{ Report.BackupDir / TEXT("Replaced/Content"), DestinationDir },
		{ Report.BackupDir / TEXT("Replaced/ExternalActors"), DestinationActorsDir },
		{ Report.BackupDir / TEXT("Replaced/ExternalObjects"), DestinationObjectsDir },
	};
	return RunBlocking([&Pairs]()
	{
		IFileManager& Files = IFileManager::Get();
		bool bAnyBackedUp = false;
		for (const TPair<FString, FString>& Pair : Pairs)
		{
			if (!Files.DirectoryExists(*Pair.Key))
			{
				// Nothing was backed up from here; anything there now cannot be told apart from what a clear left.
				if (Files.DirectoryExists(*Pair.Value) && GetNonMetadataDirStats(Pair.Value).Files > 0)
				{
					return false;
				}
				continue;
			}
			bAnyBackedUp = true;
			// Every file the backup copied from the destination is still there, unchanged: nothing was deleted.
			if (!Files.DirectoryExists(*Pair.Value) || !HaveIdenticalSubsetFiles(Pair.Key, Pair.Value))
			{
				return false;
			}
		}
		return bAnyBackedUp;
	});
}

bool FAssetMoverPipeline::IsSameJobFolder(const FString& Recorded, const FString& Now) const
{
	// No record (a report from before folders were recorded) has nothing to compare.
	const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
	if (Recorded.IsEmpty() || Recorded.Equals(Now, Case))
	{
		return true;
	}
	// A project moved or copied as a whole keeps its folders at the same place inside it.
	if (Report.ProjectFile.IsEmpty())
	{
		return false;
	}
	const FString RecordedProjectDir = CanonicalProjectPath(FPaths::GetPath(Report.ProjectFile));
	const FString ProjectDirNow = CanonicalProjectPath(FPaths::ProjectDir());
	FString RecordedRelative = Recorded;
	FString NowRelative = Now;
	return FPaths::IsUnderDirectory(Recorded, RecordedProjectDir) && FPaths::IsUnderDirectory(Now, ProjectDirNow)
		&& FPaths::MakePathRelativeTo(RecordedRelative, *(RecordedProjectDir / TEXT("")))
		&& FPaths::MakePathRelativeTo(NowRelative, *(ProjectDirNow / TEXT("")))
		&& RecordedRelative.Equals(NowRelative, Case);
}

bool FAssetMoverPipeline::BuildReportAfterRefusedRollback(FAssetMoverReport& OutKept) const
{
	// StageRollback writes rollback/started.txt after all its checks and before it changes anything. Without it this run changed
	// nothing: the observer, the log and the exit code report the refusal, and the saved report is the move's own state as it was
	// before this run (status, stages, errors), so History and Cleanup still treat it as the move it is. The reason is kept as a
	// warning.
	if (!bHasReportBeforeRollback || ReportBeforeRollback.Status.IsEmpty() || FPaths::FileExists(JobDir / TEXT("rollback/started.txt")))
	{
		return false;
	}
	OutKept = ReportBeforeRollback;
	// A report from before the folders were recorded keeps what this run found, as any resumed run would.
	if (OutKept.SourceDiskDir.IsEmpty() && OutKept.DestinationDiskDir.IsEmpty())
	{
		OutKept.SourceDiskDir = Report.SourceDiskDir;
		OutKept.DestinationDiskDir = Report.DestinationDiskDir;
	}
	for (const FString& RefusalError : Report.Errors)
	{
		OutKept.Warnings.AddUnique(RefusedRollbackWarningPrefix + RefusalError);
	}
	// Without a progress window only the log and the exit code have said so: the editor shows it when it next opens.
	OutKept.UnshownRollbackRefusal = Observer ? FString() : FString::Join(Report.Errors, TEXT(" "));
	if (!Observer && OutKept.UnshownRollbackRefusal.IsEmpty())
	{
		OutKept.UnshownRollbackRefusal = bStopped ? TEXT("It was stopped before it began.") : TEXT("See the job's log.");
	}
	return true;
}

void FAssetMoverPipeline::ShowFinishedToObserver()
{
	if (Observer)
	{
		NotifyReport();
		FollowUp = Observer->OnFinished(Report);
	}
}

void FAssetMoverPipeline::WriteSummary() const
{
	using namespace AssetMover::Text;
	TArray<FString> Lines;
	Lines.Add(FString::Printf(TEXT("# Asset Mover: %s"), *GetStatusLabel(Report.Status)));
	Lines.Add(FString());
	Lines.Add(GetHeadline(Report));
	const FString State = GetProjectState(Report).IsEmpty() ? GetResultSummary(Report) : GetProjectState(Report);
	if (!State.IsEmpty())
	{
		Lines.Add(FString());
		Lines.Add(State);
	}
	Lines.Add(FString());
	Lines.Add(FString::Printf(TEXT("`%s` to `%s`. Job `%s`, status `%s`, started %s, updated %s."),
		*Job.Source, *Job.Destination, *Job.JobId, *Report.Status, *Report.StartedUtc, *Report.UpdatedUtc));

	const TArray<FFinding> Findings = DescribeFindings(Report);
	if (!Findings.IsEmpty())
	{
		Lines.Add(FString());
		Lines.Add(TEXT("## What to look at"));
		Lines.Add(FString());
		for (const FFinding& Finding : Findings)
		{
			const TCHAR* Marker = Finding.Severity == ESeverity::Error ? TEXT("**Problem:** ") : Finding.Severity == ESeverity::Warning ? TEXT("**Warning:** ") : TEXT("");
			Lines.Add(FString::Printf(TEXT("- %s%s%s"), Marker, *Finding.Title, Finding.Detail.IsEmpty() ? TEXT("") : *(TEXT(". ") + Finding.Detail)));
		}
	}

	auto AddStages = [&Lines](const TCHAR* Title, const TArray<FAssetMoverStage>& Stages)
	{
		if (Stages.IsEmpty())
		{
			return;
		}
		Lines.Add(FString());
		Lines.Add(FString::Printf(TEXT("## %s"), Title));
		Lines.Add(FString());
		Lines.Add(TEXT("| Step | Result | Detail |"));
		Lines.Add(TEXT("|---|---|---|"));
		for (const FAssetMoverStage& Stage : Stages)
		{
			Lines.Add(FString::Printf(TEXT("| %s (`%s`) | %s | %s |"), *GetStageLabel(Stage.Name), *Stage.Name, *Stage.Status, *Stage.Detail.Replace(TEXT("|"), TEXT("/"))));
		}
	};
	AddStages(TEXT("Steps"), Report.Stages);

	auto AddList = [&Lines](const TCHAR* Title, const TArray<FString>& Items)
	{
		if (Items.IsEmpty())
		{
			return;
		}
		Lines.Add(FString());
		Lines.Add(FString::Printf(TEXT("## %s (%d)"), Title, Items.Num()));
		Lines.Add(FString());
		for (int32 Index = 0; Index < Items.Num() && Index < 100; ++Index)
		{
			Lines.Add(TEXT("- ") + Items[Index]);
		}
		if (Items.Num() > 100)
		{
			Lines.Add(FString::Printf(TEXT("- ... and %d more (see report.json)"), Items.Num() - 100));
		}
	};
	AddList(TEXT("Errors"), Report.Errors);
	AddList(TEXT("Warnings"), Report.Warnings);
	AddList(TEXT("Packages left with their original bytes"), Report.PackagesNotResaved);
	AddList(TEXT("Actor files that will not appear in their map"), Report.ActorFilesNotRehomed);
	AddList(TEXT("Packages a saving worker crashed on"), Report.CrashedPackages);
	AddList(TEXT("Packages that crashed verification"), Report.VerifyCrashedPackages);
	AddList(TEXT("Verify problems"), Report.VerifyProblems);
	AddList(TEXT("Preview packages added"), Report.Preview.Added);
	AddList(TEXT("Preview packages retained"), Report.Preview.Retained);
	AddList(TEXT("Preview packages removed"), Report.Preview.Removed);
	AddList(TEXT("Preview missing dependencies"), Report.Preview.MissingDependencies);
	AddList(TEXT("Preview outside references to removed packages"), Report.Preview.OutsideReferencers);
	if (!Report.Preview.LocalChangesState.IsEmpty())
	{
		Lines.Add(FString());
		Lines.Add(TEXT("## Local changes at the destination"));
		Lines.Add(FString());
		Lines.Add(FString::Printf(TEXT("State: %s. %s"), *Report.Preview.LocalChangesState, *Report.Preview.LocalChangesNote));
	}
	AddList(TEXT("Locally modified since the last move"), Report.Preview.LocallyModified);
	AddList(TEXT("Locally added since the last move"), Report.Preview.LocallyAdded);
	AddList(TEXT("Locally deleted since the last move"), Report.Preview.LocallyDeleted);
	AddList(TEXT("Removed objects (deep compare)"), Report.Preview.RemovedObjects);
	AddList(TEXT("Renamed objects (deep compare)"), Report.Preview.RenamedObjects);
	AddList(TEXT("Changed asset classes (deep compare)"), Report.Preview.ChangedClasses);
	AddList(TEXT("Referenced objects that will be missing (deep compare)"), Report.Preview.MissingReferencedObjects);
	AddList(TEXT("Project packages that import them (deep compare)"), Report.Preview.ProjectImporters);
	AddList(TEXT("Not readable (deep compare)"), Report.Preview.UnreadablePackages);
	AddList(TEXT("Portability findings"), Report.PortabilityFindings);
	AddList(TEXT("Read-only files"), Report.WriteAccess.ReadOnly);
	AddList(TEXT("Files locked by someone else"), Report.WriteAccess.LockedElsewhere);
	AddList(TEXT("Files with unknown source control state"), Report.WriteAccess.Unknown);
	{
		TArray<FString> Space;
		for (const FAssetMoverSpaceForecast& Forecast : Report.SpaceForecast)
		{
			Space.Add(AssetMover::DiskSpace::Describe(Forecast) + (Forecast.bSufficient ? FString() : FString(TEXT(" Not enough."))));
		}
		AddList(TEXT("Disk space forecast"), Space);
	}
	{
		TArray<FString> Failures;
		for (const FAssetMoverActorFailure& Failure : Report.ActorFailures)
		{
			Failures.Add(FString::Printf(TEXT("%s: %s (%s%s)"), *ShortName(Failure.OwningMap), Failure.ActorPackage.IsEmpty() ? TEXT("every actor file") : *Failure.ActorPackage, *Failure.Category,
				Failure.Dependency.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(", needs %s"), *Failure.Dependency)));
		}
		AddList(TEXT("Actor failures (retry with -RetryActorsFor)"), Failures);
	}

	Lines.Add(FString());
	Lines.Add(TEXT("## Numbers"));
	Lines.Add(FString());
	Lines.Add(FString::Printf(TEXT("- Packages in the pack: %d (%d content files, %d actor files, %d object files)"),
		Inventory.Packages.Num(), Inventory.ContentFiles, Inventory.ExternalActorFiles, Inventory.ExternalObjectFiles));
	int32 ResavedMaps = 0;
	for (const FAssetMoverMapResult& Map : Report.Maps)
	{
		ResavedMaps += Map.bRestored ? 0 : 1;
	}
	const int32 RestoredMaps = Report.Maps.Num() - ResavedMaps;
	Lines.Add(FString::Printf(TEXT("- Resaved: %d %s, %d %s%s"), Report.PackagesResaved, Report.PackagesResaved == 1 ? TEXT("package") : TEXT("packages"),
		ResavedMaps, ResavedMaps == 1 ? TEXT("map") : TEXT("maps"),
		RestoredMaps > 0 ? *FString::Printf(TEXT(" (%d put back)"), RestoredMaps) : TEXT("")));
	Lines.Add(FString::Printf(TEXT("- Actor files rewritten to record their new map path: %d"), Report.ActorFilesRehomed));
	Lines.Add(FString::Printf(TEXT("- Loaded cleanly afterwards: %d"), Report.VerifiedPackages));
	Lines.Add(FString::Printf(TEXT("- Files that still mention `%s/` as text: %d (the permanent redirect covers these)"), *Job.Source, Report.OldPathFiles));
	if (Report.Status == TEXT("rolled_back"))
	{
		Lines.Add(TEXT("- Redirects: removed by the rollback"));
	}
	else
	{
		Lines.Add(FString::Printf(TEXT("- Redirect added this run: %s"), Report.bRedirectAdded ? TEXT("yes") : TEXT("no")));
	}
	Lines.Add(FString::Printf(TEXT("- Backup: %s"), Report.BackupDir.IsEmpty() ? TEXT("none") : *Report.BackupDir));
	if (FPaths::DirectoryExists(JobDir / TEXT("rollback/Previous")))
	{
		Lines.Add(FString::Printf(TEXT("- Files set aside by the rollback: %s"), *(JobDir / TEXT("rollback/Previous"))));
	}
	Lines.Add(FString::Printf(TEXT("- Logs: %s"), *(JobDir / TEXT("logs"))));

	FFileHelper::SaveStringArrayToFile(Lines, *(JobDir / TEXT("report.md")), FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
}

bool FAssetMoverPipeline::IsUnsafeToRelaunch(FString* OutReason) const
{
	auto SetReason = [OutReason](const FString& Reason)
	{
		if (OutReason)
		{
			*OutReason = Reason;
		}
	};
	if (bUnsafeToRelaunch)
	{
		SetReason(TEXT("this run hit a recovery problem it could not clean up"));
		return true;
	}
	if (bChildStillRunning.Load())
	{
		SetReason(TEXT("a worker process of this run is still running"));
		return true;
	}
	const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
	FString EffectiveJobDir = !JobDir.IsEmpty()
		? FPaths::ConvertRelativePathToFull(JobDir)
		: (IsValidJobId(Job.JobId) ? GetJobDirectory(Job.JobId) : FString());
	FPaths::NormalizeDirectoryName(EffectiveJobDir);

	TArray<FString> CandidateJobDirs;
	if (!EffectiveJobDir.IsEmpty())
	{
		CandidateJobDirs.Add(EffectiveJobDir);
	}
	for (const FString& ListedId : ListJobIds())
	{
		FString ListedDir = GetJobDirectory(ListedId);
		FPaths::NormalizeDirectoryName(ListedDir);
		if (!CandidateJobDirs.ContainsByPredicate([&ListedDir, Case](const FString& Existing) { return Existing.Equals(ListedDir, Case); }))
		{
			CandidateJobDirs.Add(ListedDir);
		}
	}

	// A completed snapshot with no committed marker is the only record of a map whose resave may have stopped half way.
	// A map whose result is already checkpointed in the job report finished; only its marker cleanup was interrupted.
	auto FindUncommittedSnapshot = [](const FString& CheckDir, const FAssetMoverReport* ReportA, const FAssetMoverReport* ReportB) -> FString
	{
		TArray<FString> Markers;
		IFileManager::Get().FindFilesRecursive(Markers, *(CheckDir / TEXT("snapshots")), TEXT("complete.txt"), true, false, false);
		for (const FString& Marker : Markers)
		{
			const FString MarkerDir = FPaths::GetPath(Marker);
			if (FPaths::FileExists(MarkerDir / TEXT("committed.txt")))
			{
				continue;
			}
			if (ReportA || ReportB)
			{
				FString MarkerText;
				FString MapName;
				if (FFileHelper::LoadFileToString(MarkerText, *Marker))
				{
					TArray<FString> Lines;
					MarkerText.ParseIntoArrayLines(Lines);
					MapName = Lines.IsEmpty() ? FString() : Lines[0].TrimStartAndEnd();
				}
				auto HasMap = [&MapName](const FAssetMoverReport* Candidate)
				{
					return Candidate && Candidate->Maps.ContainsByPredicate([&MapName](const FAssetMoverMapResult& Result) { return Result.PackageName == MapName; });
				};
				if (!MapName.IsEmpty() && (HasMap(ReportA) || HasMap(ReportB)))
				{
					continue;
				}
			}
			return MarkerDir;
		}
		return FString();
	};

	for (const FString& CheckDir : CandidateJobDirs)
	{
		const FString JobName = FPaths::GetCleanFilename(CheckDir);
		const bool bHasRestoreMarker = IsMapRestoreUnfinished(CheckDir);
		const bool bHasRollbackMarker = FPaths::FileExists(CheckDir / TEXT("rollback/started.txt"));
		const bool bIsCurrentJob = !EffectiveJobDir.IsEmpty() && CheckDir.Equals(EffectiveJobDir, Case);
		FAssetMoverReport DiskReport;
		const bool bHaveDiskReport = LoadJson(DiskReport, CheckDir / TEXT("report.json"));
		FString EffectiveStatus = bIsCurrentJob ? Report.Status : FString();
		if (EffectiveStatus.IsEmpty() && bHaveDiskReport)
		{
			EffectiveStatus = DiskReport.Status;
		}
		if (EffectiveStatus == TEXT("rolled_back"))
		{
			continue;
		}
		if (bHasRestoreMarker || bHasRollbackMarker)
		{
			SetReason(FString::Printf(TEXT("job %s has an unfinished %s (%s)"), *JobName,
				bHasRestoreMarker ? TEXT("map restore") : TEXT("rollback"),
				bHasRestoreMarker ? TEXT("restore-in-progress.txt") : TEXT("rollback/started.txt")));
			return true;
		}
		// A move that ran without installing its redirects leaves references pointing at the old paths.
		const FAssetMoverReport* StageReport = bIsCurrentJob && !Report.Stages.IsEmpty() ? &Report : (bHaveDiskReport ? &DiskReport : nullptr);
		// A replacement whose old destination was (or may have been) deleted but whose new pack is not installed leaves the
		// project without that content. Without a readable report only the clear-started marker can tell.
		const bool bClearRan = StageReport ? HasClearedDestination(CheckDir, *StageReport) : FPaths::FileExists(CheckDir / TEXT("clear-started.txt"));
		if (bClearRan)
		{
			const FAssetMoverStage* ClearedMoveInfo = StageReport
				? StageReport->Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("Move"); })
				: nullptr;
			if (!StageReport)
			{
				SetReason(FString::Printf(TEXT("job %s started clearing the old destination and its report.json is missing or unreadable"), *JobName));
				return true;
			}
			if (!(ClearedMoveInfo && ClearedMoveInfo->Status == TEXT("done")))
			{
				SetReason(FString::Printf(TEXT("job %s cleared the old destination but has not installed the replacement yet"), *JobName));
				return true;
			}
		}
		if (!StageReport && FPaths::FileExists(CheckDir / TEXT("move-started.txt")))
		{
			SetReason(FString::Printf(TEXT("job %s started moving the pack and its report.json is missing or unreadable"), *JobName));
			return true;
		}
		if (StageReport)
		{
			const FAssetMoverStage* MoveStageInfo = StageReport->Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("Move"); });
			const FAssetMoverStage* RedirectStageInfo = StageReport->Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("Redirect"); });
			// A "stopped" Move without the stopped-before-it-began mark may have moved files (see StageNeverStarted), unless this
			// version ran it and it never wrote move-started.txt (MayHaveMoved).
			const bool bMoveRan = MoveStageInfo && MayHaveMoved(CheckDir, *StageReport);
			const bool bRedirectSettled = RedirectStageInfo && (RedirectStageInfo->Status == TEXT("done") || RedirectStageInfo->Status == TEXT("skipped"));
			if (bMoveRan && !bRedirectSettled)
			{
				SetReason(FString::Printf(TEXT("job %s moved the pack but has not installed its redirects yet"), *JobName));
				return true;
			}
		}
		if (FPaths::FileExists(CheckDir / TEXT("package-snapshot/filename.txt")))
		{
			SetReason(FString::Printf(TEXT("job %s has an unrestored package snapshot (package-snapshot/filename.txt)"), *JobName));
			return true;
		}
		const FString SnapshotPath = FindUncommittedSnapshot(CheckDir, bIsCurrentJob ? &Report : nullptr, bHaveDiskReport ? &DiskReport : nullptr);
		if (!SnapshotPath.IsEmpty())
		{
			SetReason(FString::Printf(TEXT("job %s has an unrestored map snapshot at %s"), *JobName, *SnapshotPath));
			return true;
		}
	}

	FString ChildInfo;
	if (HasAnyRunningJobChild(&ChildInfo, false))
	{
		SetReason(FString::Printf(TEXT("a worker is still running (%s)"), *ChildInfo));
		return true;
	}
	return false;
}

void FAssetMoverPipeline::RelaunchEditorIfRequested() const
{
	if (!Job.bRelaunchEditor)
	{
		return;
	}
	FString UnsafeReason;
	if (IsUnsafeToRelaunch(&UnsafeReason))
	{
		UE_LOG(LogAssetMover, Warning, TEXT("Skipped reopening the editor because %s. Finish or roll back that job, then open the editor."), *UnsafeReason);
		return;
	}
	if (Job.WaitForPid > 0 && Job.WaitForPid <= static_cast<int64>(MAX_uint32)
		&& GetProcessState(static_cast<uint32>(Job.WaitForPid)) != EProcessState::Gone)
	{
		return;
	}
	const FString Editor = GetEditorExecutable();
	UE_LOG(LogAssetMover, Display, TEXT("Reopening the editor."));
	FString Arguments = FString::Printf(TEXT("\"%s\""), *GetProjectFileFull());
	// Someone who forces a display driver (for example X11 instead of Wayland) gets the editor back on the same one.
	FString VideoDriver;
	if (FParse::Value(FCommandLine::Get(), TEXT("sdlvideodriver="), VideoDriver))
	{
		Arguments += FString::Printf(TEXT(" -sdlvideodriver=%s"), *VideoDriver);
	}
	FProcHandle Process = FPlatformProcess::CreateProc(*Editor, *Arguments, true, false, false, nullptr, 0, nullptr, nullptr);
	if (Process.IsValid())
	{
		FPlatformProcess::CloseProc(Process);
	}
	else
	{
		UE_LOG(LogAssetMover, Warning, TEXT("Could not reopen the editor at %s."), *Editor);
	}
}
