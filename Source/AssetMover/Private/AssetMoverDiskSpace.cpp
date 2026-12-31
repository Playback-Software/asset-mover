#include "AssetMoverDiskSpace.h"

#include "AssetMoverCore.h"
#include "AssetMoverText.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "Misc/Paths.h"

#if PLATFORM_UNIX || PLATFORM_MAC
#include <sys/stat.h>
#endif

namespace AssetMover::DiskSpace
{
	namespace
	{
		/** The nearest folder at or above Path that exists, so the volume of a folder that is about to be created can be read. */
		FString NearestExistingFolder(const FString& Path)
		{
			FString Current = FPaths::ConvertRelativePathToFull(Path);
			FPaths::NormalizeDirectoryName(Current);
			while (!Current.IsEmpty() && !IFileManager::Get().DirectoryExists(*Current))
			{
				const FString Parent = FPaths::GetPath(Current);
				if (Parent == Current)
				{
					break;
				}
				Current = Parent;
			}
			return Current;
		}

		bool AreSameVolume(const FString& A, const FString& B)
		{
			return A == B;
		}
	}

	FString GetVolumeKey(const FString& Path)
	{
		const FString Folder = NearestExistingFolder(Path);
#if PLATFORM_UNIX || PLATFORM_MAC
		struct stat Info;
		const FTCHARToUTF8 Utf8(*Folder);
		if (!Folder.IsEmpty() && stat(Utf8.Get(), &Info) == 0)
		{
			return FString::Printf(TEXT("dev:%llu"), static_cast<uint64>(Info.st_dev));
		}
#else
		// A drive letter, or a network share (\\server\share), identifies the volume.
		FString Normalized = Folder;
		Normalized.ReplaceInline(TEXT("\\"), TEXT("/"));
		if (Normalized.Len() >= 2 && Normalized[1] == TEXT(':'))
		{
			return Normalized.Left(2).ToLower();
		}
		if (Normalized.StartsWith(TEXT("//")))
		{
			TArray<FString> Parts;
			Normalized.ParseIntoArray(Parts, TEXT("/"), true);
			if (Parts.Num() >= 2)
			{
				return FString::Printf(TEXT("//%s/%s"), *Parts[0].ToLower(), *Parts[1].ToLower());
			}
		}
#endif
		return FString::Printf(TEXT("path:%s"), *Folder);
	}

	bool GetFreeBytes(const FString& Path, int64& OutFreeBytes)
	{
		const FString Folder = NearestExistingFolder(Path);
		uint64 Total = 0;
		uint64 Free = 0;
		if (Folder.IsEmpty() || !FPlatformMisc::GetDiskTotalAndFreeSpace(Folder, Total, Free))
		{
			OutFreeBytes = -1;
			return false;
		}
		OutFreeBytes = static_cast<int64>(Free);
		return true;
	}

	FDemand MakeDemand(const FString& Path, int64 PeakBytes, int64 NetBytes, const FString& Reason)
	{
		FDemand Demand;
		Demand.Path = Path;
		Demand.Volume = GetVolumeKey(Path);
		Demand.PeakBytes = PeakBytes;
		Demand.NetBytes = NetBytes;
		Demand.Reason = Reason;
		return Demand;
	}

	int64 ReserveBytesFromGigabytes(int32 Gigabytes)
	{
		return static_cast<int64>(FMath::Max(0, Gigabytes)) * 1024ll * 1024ll * 1024ll;
	}

	TArray<FAssetMoverSpaceForecast> Forecast(const TArray<FPhase>& Phases, FFreeSpaceFn GetFree, int64 ReserveBytes)
	{
		// Volumes in the order they first appear, so the report reads in step order.
		TArray<FString> Volumes;
		TMap<FString, FString> PathByVolume;
		for (const FPhase& Phase : Phases)
		{
			for (const FDemand& Demand : Phase.Demands)
			{
				if (!PathByVolume.Contains(Demand.Volume))
				{
					PathByVolume.Add(Demand.Volume, Demand.Path);
					Volumes.Add(Demand.Volume);
				}
			}
		}

		TArray<FAssetMoverSpaceForecast> Result;
		for (const FString& Volume : Volumes)
		{
			int64 Carry = 0;
			int64 Peak = 0;
			FString PeakPhase;
			for (const FPhase& Phase : Phases)
			{
				int64 During = Carry;
				for (const FDemand& Demand : Phase.Demands)
				{
					if (AreSameVolume(Demand.Volume, Volume))
					{
						During += Demand.PeakBytes;
						Carry += Demand.NetBytes;
					}
				}
				// Carry is updated inside the loop for NetBytes; During already holds Carry before this phase.
				if (During > Peak)
				{
					Peak = During;
					PeakPhase = Phase.Name;
				}
			}
			// Carry was advanced demand by demand above, which is the same as advancing by the phase total after it.
			if (Carry > Peak)
			{
				Peak = Carry;
				PeakPhase = Phases.IsEmpty() ? FString() : Phases.Last().Name;
			}

			FAssetMoverSpaceForecast& Item = Result.AddDefaulted_GetRef();
			Item.Path = PathByVolume[Volume];
			Item.PeakBytes = FMath::Max<int64>(0, Peak);
			Item.ReserveBytes = FMath::Max<int64>(0, ReserveBytes);
			Item.PeakPhase = PeakPhase;
			Item.FreeBytes = GetFree(Item.Path);
			if (Item.FreeBytes < 0)
			{
				Item.bSufficient = true;
				Item.Note = TEXT("Free space could not be read, so this volume was not checked.");
			}
			else
			{
				Item.bSufficient = Item.FreeBytes >= Item.PeakBytes + Item.ReserveBytes;
			}
		}
		return Result;
	}

	TArray<FAssetMoverSpaceForecast> Forecast(const TArray<FPhase>& Phases, int64 ReserveBytes)
	{
		return Forecast(Phases, [](const FString& Path)
		{
			int64 Free = -1;
			return GetFreeBytes(Path, Free) ? Free : static_cast<int64>(-1);
		}, ReserveBytes);
	}

	TArray<FPhase> BuildMovePhases(const FMoveSizes& Sizes)
	{
		TArray<FPhase> Phases;
		const int64 BackupBytes = Sizes.SourceBytes + (Sizes.bReplace ? Sizes.ReplacedBytes : 0);
		if (Sizes.bBackup && !Sizes.bBackupDone && BackupBytes > 0)
		{
			FPhase& Phase = Phases.AddDefaulted_GetRef();
			Phase.Name = TEXT("Backup");
			Phase.Demands.Add(MakeDemand(Sizes.BackupDir, BackupBytes, BackupBytes, TEXT("full backup of the pack and of what it replaces")));
		}
		if (Sizes.bReplace && !Sizes.bClearDone && Sizes.ReplacedBytes > 0)
		{
			// The old destination is deleted once it is backed up; the space is free again for the staged copy of the new pack.
			FPhase& Phase = Phases.AddDefaulted_GetRef();
			Phase.Name = TEXT("ClearDestination");
			Phase.Demands.Add(MakeDemand(Sizes.DestinationDir, 0, -Sizes.ReplacedBytes, TEXT("old destination removed")));
		}
		if (!Sizes.bMoveDone && Sizes.SourceBytes > 0)
		{
			const FDemand ToDestination = MakeDemand(Sizes.DestinationDir, Sizes.SourceBytes, Sizes.SourceBytes, TEXT("copy staged beside the destination"));
			const FDemand FromSource = MakeDemand(Sizes.SourceDir, 0, -Sizes.SourceBytes, TEXT("source removed after the copy is verified"));
			// On one volume the move is a rename: nothing is copied, and space already in use stays in use.
			if (!AreSameVolume(ToDestination.Volume, FromSource.Volume))
			{
				FPhase& Phase = Phases.AddDefaulted_GetRef();
				Phase.Name = TEXT("Move");
				Phase.Demands.Add(ToDestination);
				Phase.Demands.Add(FromSource);
			}
		}
		if (!Sizes.bResaveDone)
		{
			if (Sizes.LargestPackageBytes > 0)
			{
				FPhase& Phase = Phases.AddDefaulted_GetRef();
				Phase.Name = TEXT("ResaveAssets");
				Phase.Demands.Add(MakeDemand(Sizes.JobDir, Sizes.LargestPackageBytes, 0, TEXT("snapshot of the package being resaved")));
			}
			if (Sizes.LargestMapBytes > 0)
			{
				FPhase& Phase = Phases.AddDefaulted_GetRef();
				Phase.Name = TEXT("ResaveMaps");
				Phase.Demands.Add(MakeDemand(Sizes.JobDir, Sizes.LargestMapBytes, 0, TEXT("snapshot of the map being resaved, with its actor and object files")));
			}
		}
		return Phases;
	}

	TArray<FPhase> BuildRollbackPhases(const TArray<FRollbackFolder>& Folders, const FString& JobDir)
	{
		TArray<FPhase> Phases;
		FPhase Park;
		Park.Name = TEXT("Park live files");
		for (const FRollbackFolder& Folder : Folders)
		{
			if (Folder.LiveBytes <= 0)
			{
				continue;
			}
			const FDemand Parked = MakeDemand(JobDir, Folder.LiveBytes, Folder.LiveBytes, TEXT("live files parked in the job folder"));
			const FDemand Freed = MakeDemand(Folder.LiveDir, 0, -Folder.LiveBytes, TEXT("live files leave their folder"));
			// A rename inside one volume parks the files without copying them.
			if (!AreSameVolume(Parked.Volume, Freed.Volume))
			{
				Park.Demands.Add(Parked);
				Park.Demands.Add(Freed);
			}
		}
		if (!Park.Demands.IsEmpty())
		{
			Phases.Add(MoveTemp(Park));
		}
		FPhase Stage;
		Stage.Name = TEXT("Stage restore");
		for (const FRollbackFolder& Folder : Folders)
		{
			if (Folder.BackupBytes > 0)
			{
				Stage.Demands.Add(MakeDemand(Folder.LiveDir, Folder.BackupBytes, Folder.BackupBytes, TEXT("backup copied beside the live folder")));
			}
		}
		if (!Stage.Demands.IsEmpty())
		{
			Phases.Add(MoveTemp(Stage));
		}
		return Phases;
	}

	namespace
	{
		/** The part of a file name that ties sidecars to their package: everything before the first period of the clean name. */
		FString PackageStem(const FString& RelativePath)
		{
			const FString Directory = FPaths::GetPath(RelativePath);
			const FString Clean = FPaths::GetCleanFilename(RelativePath);
			int32 Period = INDEX_NONE;
			const FString Stem = Clean.FindChar(TEXT('.'), Period) ? Clean.Left(Period) : Clean;
			return Directory.IsEmpty() ? Stem : Directory / Stem;
		}
	}

	void FindLargest(const TArray<FFileSize>& Content, const TArray<FFileSize>& Actors, const TArray<FFileSize>& Objects, int64& OutLargestPackage, int64& OutLargestMap)
	{
		OutLargestPackage = 0;
		OutLargestMap = 0;
		TMap<FString, int64> PackageBytes;
		for (const FFileSize& File : Content)
		{
			PackageBytes.FindOrAdd(PackageStem(File.RelativePath)) += FMath::Max<int64>(0, File.Size);
		}
		for (const TPair<FString, int64>& Pair : PackageBytes)
		{
			OutLargestPackage = FMath::Max(OutLargestPackage, Pair.Value);
		}
		for (const FFileSize& File : Content)
		{
			if (!File.RelativePath.EndsWith(TEXT(".umap"), ESearchCase::IgnoreCase))
			{
				continue;
			}
			const FString Stem = PackageStem(File.RelativePath);
			int64 MapBytes = PackageBytes.FindRef(Stem);
			for (const TArray<FFileSize>* Group : { &Actors, &Objects })
			{
				for (const FFileSize& Other : *Group)
				{
					if (Other.RelativePath.StartsWith(Stem + TEXT("/"), ESearchCase::IgnoreCase))
					{
						MapBytes += FMath::Max<int64>(0, Other.Size);
					}
				}
			}
			OutLargestMap = FMath::Max(OutLargestMap, MapBytes);
		}
	}

	FString Describe(const FAssetMoverSpaceForecast& Forecast)
	{
		const FString Peak = Text::FormatBytes(Forecast.PeakBytes);
		const FString Reserve = Text::FormatBytes(Forecast.ReserveBytes);
		if (Forecast.FreeBytes < 0)
		{
			return FString::Printf(TEXT("%s: needs %s at its peak (%s) plus a %s reserve; free space is unknown."), *Forecast.Path, *Peak, *Forecast.PeakPhase, *Reserve);
		}
		return FString::Printf(TEXT("%s: needs %s at its peak (%s) plus a %s reserve, %s free."), *Forecast.Path, *Peak, *Forecast.PeakPhase, *Reserve,
			*Text::FormatBytes(Forecast.FreeBytes));
	}
}
