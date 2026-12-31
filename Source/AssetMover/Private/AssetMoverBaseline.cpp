#include "AssetMoverBaseline.h"

#include "AssetMoverCore.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/SecureHash.h"

namespace AssetMover::Baseline
{
	namespace
	{
		const TCHAR* const BaselineKind = TEXT("destination-baseline");
	}

	FChangeSet Diff(const FAssetMoverBackupManifest& Baseline, const FAssetMoverBackupManifest& Current)
	{
		FChangeSet Changes;
		// Names are compared exactly: on a case-sensitive file system Foo.uasset and foo.uasset are two files.
		TExactStringMap<const FAssetMoverBackupFile*> Before;
		Before.Reserve(Baseline.Files.Num());
		for (const FAssetMoverBackupFile& File : Baseline.Files)
		{
			Before.Add(File.RelativePath, &File);
		}
		FExactStringSet Seen;
		for (const FAssetMoverBackupFile& File : Current.Files)
		{
			const FString Key = File.RelativePath;
			Seen.Add(Key);
			const FAssetMoverBackupFile* const* Old = Before.Find(Key);
			if (!Old)
			{
				Changes.Added.Add(File.RelativePath);
			}
			else if ((*Old)->Size != File.Size || !(*Old)->Hash.Equals(File.Hash, ESearchCase::IgnoreCase))
			{
				Changes.Modified.Add(File.RelativePath);
			}
		}
		for (const FAssetMoverBackupFile& File : Baseline.Files)
		{
			if (!Seen.Contains(File.RelativePath))
			{
				Changes.Deleted.Add(File.RelativePath);
			}
		}
		Changes.Modified.Sort();
		Changes.Added.Sort();
		Changes.Deleted.Sort();
		return Changes;
	}

	EState Judge(const FAssetMoverBackupManifest& Baseline, const FString& CanonicalDestination, FString& OutNote)
	{
		if (Baseline.Kind != BaselineKind)
		{
			OutNote = TEXT("The recorded baseline is not a destination baseline.");
			return EState::Stale;
		}
		if (Baseline.CanonicalDestination.IsEmpty() || !Baseline.CanonicalDestination.Equals(CanonicalDestination, PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive))
		{
			OutNote = FString::Printf(TEXT("The baseline from job %s describes %s, not this destination."), *Baseline.JobId, *Baseline.CanonicalDestination);
			return EState::Stale;
		}
		if (Baseline.Files.IsEmpty())
		{
			OutNote = FString::Printf(TEXT("The baseline from job %s lists no files."), *Baseline.JobId);
			return EState::Stale;
		}
		OutNote = FString::Printf(TEXT("Baseline recorded by job %s on %s (%d files)."), *Baseline.JobId, *Baseline.CapturedUtc, Baseline.Files.Num());
		return EState::Valid;
	}

	EVerdict Decide(const FAssetMoverPreview& Preview, EAssetMoverLocalChangesPolicy Policy, FString& OutMessage)
	{
		OutMessage.Reset();
		if (Policy == EAssetMoverLocalChangesPolicy::Allow || Preview.LocalChangesState.IsEmpty() || Preview.LocalChangesState == TEXT("none"))
		{
			return EVerdict::Clear;
		}
		if (Preview.LocalChangesState == TEXT("unknown"))
		{
			OutMessage = FString::Printf(TEXT("Local changes could not be checked: %s Files someone edited by hand at the destination are not distinguishable from the pack's own, and the backup is the only way back."), *Preview.LocalChangesNote);
			return EVerdict::Warn;
		}
		OutMessage = FString::Printf(TEXT("Files at the destination changed since the last move recorded it: %d modified, %d added, %d deleted (for example %s). Replacing it overwrites them; they are kept in the backup. Asset Mover does not merge packages."),
			Preview.LocallyModified.Num(), Preview.LocallyAdded.Num(), Preview.LocallyDeleted.Num(),
			!Preview.LocallyModified.IsEmpty() ? *Preview.LocallyModified[0] : !Preview.LocallyAdded.IsEmpty() ? *Preview.LocallyAdded[0] : *Preview.LocallyDeleted[0]);
		if (Policy == EAssetMoverLocalChangesPolicy::Block)
		{
			OutMessage += TEXT(" The run was told to block on local changes (-LocalChanges=Block); use Warn or Allow to go ahead.");
			return EVerdict::Block;
		}
		return EVerdict::Warn;
	}

	FString GetBaselinesDirectory()
	{
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Baselines"));
	}

	FString GetKey(const FString& CanonicalDestination)
	{
		const FTCHARToUTF8 Utf8(*CanonicalDestination);
		return FMD5::HashBytes(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
	}

	FString GetBaselinePath(const FString& CanonicalDestination)
	{
		return GetBaselinesDirectory() / GetKey(CanonicalDestination) / TEXT("baseline.json");
	}

	TArray<TPair<FString, FString>> MakeFolders(const FString& ContentDir, const FString& ActorsDir, const FString& ObjectsDir)
	{
		TArray<TPair<FString, FString>> Folders;
		Folders.Emplace(TEXT("Content"), ContentDir);
		Folders.Emplace(TEXT("ExternalActors"), ActorsDir);
		Folders.Emplace(TEXT("ExternalObjects"), ObjectsDir);
		return Folders;
	}

	EState Load(const FString& CanonicalDestination, FAssetMoverBackupManifest& OutBaseline, FString& OutNote)
	{
		const FString Path = GetBaselinePath(CanonicalDestination);
		if (!FPaths::FileExists(Path))
		{
			OutNote = TEXT("No baseline has been recorded for this destination (it was not filled by a move from this version).");
			return EState::Missing;
		}
		OutBaseline = FAssetMoverBackupManifest();
		if (!LoadJson(OutBaseline, Path))
		{
			OutNote = FString::Printf(TEXT("The baseline %s could not be read."), *Path);
			return EState::Unreadable;
		}
		return Judge(OutBaseline, CanonicalDestination, OutNote);
	}

	bool Compare(const FString& CanonicalDestination, const TArray<TPair<FString, FString>>& Folders, FAssetMoverPreview& InOutPreview, FString& OutError)
	{
		InOutPreview.LocallyModified.Reset();
		InOutPreview.LocallyAdded.Reset();
		InOutPreview.LocallyDeleted.Reset();
		FAssetMoverBackupManifest Baseline;
		FString Note;
		const EState State = Load(CanonicalDestination, Baseline, Note);
		InOutPreview.LocalChangesNote = Note;
		if (State != EState::Valid)
		{
			InOutPreview.LocalChangesState = TEXT("unknown");
			return true;
		}
		FAssetMoverBackupManifest Current;
		if (!BuildFolderManifest(Folders, Current, OutError))
		{
			return false;
		}
		const FChangeSet Changes = Diff(Baseline, Current);
		InOutPreview.LocallyModified = Changes.Modified;
		InOutPreview.LocallyAdded = Changes.Added;
		InOutPreview.LocallyDeleted = Changes.Deleted;
		InOutPreview.LocalChangesState = Changes.HasChanges() ? TEXT("changes") : TEXT("none");
		return true;
	}

	bool Capture(const FAssetMoverJob& Job, const FString& CanonicalDestination, const TArray<TPair<FString, FString>>& Folders, const FString& JobDir, int32& OutFiles, FString& OutError)
	{
		OutFiles = 0;
		FAssetMoverBackupManifest Fresh;
		if (!BuildFolderManifest(Folders, Fresh, OutError))
		{
			return false;
		}
		if (Fresh.Files.IsEmpty())
		{
			OutError = TEXT("The destination holds no files to record.");
			return false;
		}
		Fresh.Kind = BaselineKind;
		Fresh.JobId = Job.JobId;
		Fresh.Destination = Job.Destination;
		Fresh.CanonicalDestination = CanonicalDestination;
		Fresh.CapturedUtc = UtcNow();

		const FString Path = GetBaselinePath(CanonicalDestination);
		const FString PreviousPath = JobDir / TEXT("baseline-previous.json");
		const FString NonePath = JobDir / TEXT("baseline-previous-none.txt");
		// The first capture for a job keeps what it replaced; a retry that captures again must not keep its own earlier baseline.
		if (!FPaths::FileExists(PreviousPath) && !FPaths::FileExists(NonePath))
		{
			FAssetMoverBackupManifest Existing;
			if (!FPaths::FileExists(Path) || !LoadJson(Existing, Path))
			{
				// Nothing before it, or nothing readable enough to put back.
				if (!WriteTextAtomically(NonePath, Job.JobId))
				{
					OutError = FString::Printf(TEXT("Could not write %s."), *NonePath);
					return false;
				}
			}
			else if (Existing.JobId != Job.JobId && !SaveJson(Existing, PreviousPath))
			{
				OutError = FString::Printf(TEXT("Could not keep the previous baseline in %s."), *PreviousPath);
				return false;
			}
		}
		if (!SaveJson(Fresh, Path))
		{
			OutError = FString::Printf(TEXT("Could not write the baseline %s."), *Path);
			return false;
		}
		OutFiles = Fresh.Files.Num();
		return true;
	}

	bool ShouldRecordOnFinish(bool bIsRetry, bool bIsRollback)
	{
		return !bIsRetry && !bIsRollback;
	}

	bool RestoreAfterRollback(const FString& JobId, const FString& CanonicalDestination, const FString& JobDir, FString& OutError)
	{
		const FString Path = GetBaselinePath(CanonicalDestination);
		FAssetMoverBackupManifest Current;
		if (!FPaths::FileExists(Path) || !LoadJson(Current, Path) || Current.JobId != JobId)
		{
			// Another job's baseline, or none: not this job's to change.
			return true;
		}
		const FString PreviousPath = JobDir / TEXT("baseline-previous.json");
		const FString NonePath = JobDir / TEXT("baseline-previous-none.txt");
		IFileManager& Files = IFileManager::Get();
		if (FPaths::FileExists(PreviousPath))
		{
			FAssetMoverBackupManifest Previous;
			if (!LoadJson(Previous, PreviousPath) || !SaveJson(Previous, Path))
			{
				OutError = FString::Printf(TEXT("Could not put the previous baseline back from %s."), *PreviousPath);
				return false;
			}
			Files.Delete(*PreviousPath, false, true, true);
			return true;
		}
		if (FPaths::FileExists(NonePath))
		{
			if (!Files.Delete(*Path, false, true, true))
			{
				OutError = FString::Printf(TEXT("Could not remove the baseline %s."), *Path);
				return false;
			}
			Files.Delete(*NonePath, false, true, true);
			return true;
		}
		// This job's baseline with no record of what it replaced: it describes files the rollback just removed, so it is no longer true.
		if (!Files.Delete(*Path, false, true, true))
		{
			OutError = FString::Printf(TEXT("Could not remove the baseline %s."), *Path);
			return false;
		}
		return true;
	}
}
