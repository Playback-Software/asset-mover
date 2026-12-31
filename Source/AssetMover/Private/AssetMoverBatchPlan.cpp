#include "AssetMoverBatchPlan.h"

#include "AssetMoverCore.h"
#include "AssetMoverDiskSpace.h"
#include "AssetMoverIntegrity.h"
#include "AssetMoverLog.h"
#include "AssetMoverSettings.h"
#include "AssetMoverText.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"

namespace AssetMover::BatchPlan
{
	namespace
	{
		constexpr int32 MaxReferenceNotes = 20;

		bool IsUnder(const FString& Path, const FString& Root)
		{
			return IsUnderContentPath(NormalizeContentPath(Path), Root);
		}

		struct FResolved
		{
			bool bExists = false;
			int64 Bytes = 0;
		};

		FResolved Resolve(const TArray<FAssetMoverJob>& Jobs, int32 Limit, const FString& Path, int32 RootIndex, const FWorld& World)
		{
			for (int32 Index = Limit - 1; Index >= 0; --Index)
			{
				const TArray<FString> Sources = GetRoots(Jobs[Index].Source);
				const TArray<FString> Destinations = GetRoots(Jobs[Index].Destination);
				if (IsUnder(Path, Destinations[RootIndex]))
				{
					// What is there now is what job Index moved in from its source (a replace leaves nothing of the old pack).
					return Resolve(Jobs, Index, RemapPackageName(NormalizeContentPath(Path), Destinations[RootIndex], Sources[RootIndex]), RootIndex, World);
				}
				if (IsUnder(Path, Sources[RootIndex]))
				{
					return FResolved();
				}
			}
			FResolved Result;
			Result.bExists = World.BaseExists ? World.BaseExists(Path) : false;
			Result.Bytes = Result.bExists && World.BaseBytes ? World.BaseBytes(Path) : 0;
			return Result;
		}
	}

	TArray<FString> GetRoots(const FString& ContentPath)
	{
		return { NormalizeContentPath(ContentPath), GetExternalActorsPath(ContentPath), GetExternalObjectsPath(ContentPath) };
	}

	bool ExistsBefore(const TArray<FAssetMoverJob>& Jobs, int32 Limit, const FString& Path, int32 RootIndex, const FWorld& World)
	{
		return Resolve(Jobs, Limit, Path, RootIndex, World).bExists;
	}

	int64 BytesBefore(const TArray<FAssetMoverJob>& Jobs, int32 Limit, const FString& Path, int32 RootIndex, const FWorld& World)
	{
		return Resolve(Jobs, Limit, Path, RootIndex, World).Bytes;
	}

	FAssetMoverBatchPlan Simulate(const TArray<FAssetMoverJob>& InJobs, const FWorld& World)
	{
		FAssetMoverBatchPlan Plan;
		TArray<FAssetMoverJob> Jobs = InJobs;
		for (FAssetMoverJob& Job : Jobs)
		{
			Job.Source = NormalizeContentPath(Job.Source);
			Job.Destination = NormalizeContentPath(Job.Destination);
		}
		FString VirtualIni = World.IniText;

		for (int32 Index = 0; Index < Jobs.Num(); ++Index)
		{
			const FAssetMoverJob& Job = Jobs[Index];
			FAssetMoverPlanJob& Item = Plan.Jobs.AddDefaulted_GetRef();
			Item.Index = Index + 1;
			Item.Source = Job.Source;
			Item.Destination = Job.Destination;
			Item.bReplaceExisting = Job.bReplaceExisting;

			auto Note = [&](const FString& Message, bool bConflict)
			{
				Item.Notes.Add(Message);
				if (bConflict)
				{
					Item.Status = TEXT("conflict");
					Plan.Conflicts.Add(FString::Printf(TEXT("Job %d (%s -> %s): %s"), Item.Index, *Job.Source, *Job.Destination, *Message));
				}
				else
				{
					if (Item.Status != TEXT("conflict"))
					{
						Item.Status = TEXT("warning");
					}
					Plan.Warnings.Add(FString::Printf(TEXT("Job %d (%s -> %s): %s"), Item.Index, *Job.Source, *Job.Destination, *Message));
				}
			};

			FString Invalid;
			if (World.ValidateJob)
			{
				Invalid = World.ValidateJob(Job);
			}
			else
			{
				ValidateMove(Job.Source, Job.Destination, Invalid);
			}
			if (!Invalid.IsEmpty())
			{
				Note(Invalid, true);
				continue;
			}
			if (Job.bReplaceExisting && !Job.bBackup)
			{
				Note(TEXT("Replace requires a backup."), true);
			}

			// Destinations that collide or nest, against every earlier job (each pair is reported once, at the later job).
			for (int32 Other = 0; Other < Index; ++Other)
			{
				const FAssetMoverJob& Earlier = Jobs[Other];
				if (Job.Destination.Equals(Earlier.Destination, ESearchCase::IgnoreCase))
				{
					Note(FString::Printf(TEXT("Job %d already fills the same destination."), Other + 1), true);
				}
				else if (IsUnder(Job.Destination, Earlier.Destination) || IsUnder(Earlier.Destination, Job.Destination))
				{
					Note(FString::Printf(TEXT("The destination is nested with the destination of job %d (%s)."), Other + 1, *Earlier.Destination), true);
				}
			}

			const TArray<FString> SourceRoots = GetRoots(Job.Source);
			const TArray<FString> DestinationRoots = GetRoots(Job.Destination);
			if (!ExistsBefore(Jobs, Index, SourceRoots[0], 0, World))
			{
				int32 Consumer = INDEX_NONE;
				for (int32 Other = 0; Other < Index; ++Other)
				{
					if (IsUnder(Job.Source, Jobs[Other].Source))
					{
						Consumer = Other;
					}
				}
				Note(Consumer == INDEX_NONE
					? FString(TEXT("The source folder does not exist at that point in the batch."))
					: FString::Printf(TEXT("The source was moved away by job %d."), Consumer + 1), true);
			}

			bool bDestinationExists = false;
			for (int32 Root = 0; Root < 3; ++Root)
			{
				bDestinationExists |= ExistsBefore(Jobs, Index, DestinationRoots[Root], Root, World);
			}
			if (bDestinationExists && !Job.bReplaceExisting)
			{
				Note(TEXT("The destination already exists at that point in the batch. Set bReplaceExisting to update it."), true);
			}
			else if (!bDestinationExists && Job.bReplaceExisting)
			{
				Note(TEXT("Replace was requested but nothing exists at the destination at that point in the batch."), false);
			}

			// Each job's redirects are added to the config in order, so a chain or a clash shows up where the real run would hit it.
			for (const FRedirectPair& Pair : GetRedirectsForMove(Job.Source, Job.Destination))
			{
				FString NewText;
				FString RedirectError;
				const ERedirectEdit Edit = AddRedirectToIniText(VirtualIni, Pair.OldRoot, Pair.NewRoot, NewText, RedirectError);
				if (Edit == ERedirectEdit::Conflict)
				{
					Note(RedirectError.IsEmpty() ? FString::Printf(TEXT("The redirect %s -> %s conflicts with one already planned or present."), *Pair.OldRoot, *Pair.NewRoot) : RedirectError, true);
					break;
				}
				if (Edit == ERedirectEdit::Added)
				{
					VirtualIni = NewText;
				}
			}

			for (int32 Root = 0; Root < 3; ++Root)
			{
				Item.SourceBytes += BytesBefore(Jobs, Index, SourceRoots[Root], Root, World);
				if (Job.bReplaceExisting)
				{
					Item.ReplacedBytes += BytesBefore(Jobs, Index, DestinationRoots[Root], Root, World);
				}
			}
		}

		// A replace deletes packages the new version no longer has; another job's assets may still import them.
		if (World.ListPackages && World.GetImports)
		{
			for (int32 ReplaceIndex = 0; ReplaceIndex < Jobs.Num(); ++ReplaceIndex)
			{
				const FAssetMoverJob& Replacing = Jobs[ReplaceIndex];
				if (!World.BaseExists || !Replacing.bReplaceExisting || Plan.Jobs[ReplaceIndex].Status == TEXT("conflict") || !World.BaseExists(Replacing.Destination) || !World.BaseExists(Replacing.Source))
				{
					continue;
				}
				TSet<FString> Incoming;
				for (const FString& Package : World.ListPackages(Replacing.Source))
				{
					Incoming.Add(RemapPackageName(Package, Replacing.Source, Replacing.Destination).ToLower());
				}
				TSet<FString> Removed;
				for (const FString& Package : World.ListPackages(Replacing.Destination))
				{
					if (!Incoming.Contains(Package.ToLower()))
					{
						Removed.Add(Package.ToLower());
					}
				}
				if (Removed.IsEmpty())
				{
					continue;
				}
				for (int32 OtherIndex = 0; OtherIndex < Jobs.Num(); ++OtherIndex)
				{
					const FAssetMoverJob& Other = Jobs[OtherIndex];
					if (OtherIndex == ReplaceIndex || !World.BaseExists(Other.Source) || Plan.Jobs[OtherIndex].Status == TEXT("conflict"))
					{
						continue;
					}
					int32 Found = 0;
					for (const FString& Package : World.ListPackages(Other.Source))
					{
						for (const FString& Import : World.GetImports(Package))
						{
							if (Removed.Contains(Import.ToLower()))
							{
								if (++Found <= MaxReferenceNotes)
								{
									FAssetMoverPlanJob& Item = Plan.Jobs[OtherIndex];
									const FString Message = FString::Printf(TEXT("%s references %s, which the replace in job %d removes."), *Package, *Import, ReplaceIndex + 1);
									Item.Notes.Add(Message);
									Plan.Warnings.Add(FString::Printf(TEXT("Job %d (%s -> %s): %s"), Item.Index, *Item.Source, *Item.Destination, *Message));
									if (Item.Status == TEXT("ok"))
									{
										Item.Status = TEXT("warning");
									}
								}
							}
						}
					}
					if (Found > MaxReferenceNotes)
					{
						Plan.Jobs[OtherIndex].Notes.Add(FString::Printf(TEXT("%d more references to packages that job %d removes are not listed."), Found - MaxReferenceNotes, ReplaceIndex + 1));
					}
				}
			}
		}

		Plan.bCanRun = Plan.Conflicts.IsEmpty();
		return Plan;
	}

	FString RenderSummary(const FAssetMoverBatchPlan& Plan)
	{
		FString Body = FString::Printf(TEXT("# Batch plan %s\n\n%s\n\n"), *Plan.PlanId,
			Plan.bCanRun ? TEXT("**No conflicts.** The batch can run in this order.") : TEXT("**The batch has conflicts and would stop.** Nothing was changed."));
		Body += FString::Printf(TEXT("Manifest: `%s`\nPlanned: %s\n\n## Jobs\n\n"), *Plan.ManifestPath, *Plan.GeneratedUtc);
		for (const FAssetMoverPlanJob& Job : Plan.Jobs)
		{
			Body += FString::Printf(TEXT("%d. `%s` -> `%s`%s: **%s** (%s to move%s)\n"), Job.Index, *Job.Source, *Job.Destination, Job.bReplaceExisting ? TEXT(" (replace)") : TEXT(""),
				*Job.Status, *AssetMover::Text::FormatBytes(Job.SourceBytes), Job.bReplaceExisting ? *FString::Printf(TEXT(", %s replaced"), *AssetMover::Text::FormatBytes(Job.ReplacedBytes)) : TEXT(""));
			for (const FString& Note : Job.Notes)
			{
				Body += FString::Printf(TEXT("   - %s\n"), *Note);
			}
		}
		if (!Plan.SpaceForecast.IsEmpty())
		{
			Body += TEXT("\n## Disk space\n\n");
			for (const FAssetMoverSpaceForecast& Forecast : Plan.SpaceForecast)
			{
				Body += FString::Printf(TEXT("- %s%s\n"), *DiskSpace::Describe(Forecast), Forecast.bSufficient ? TEXT("") : TEXT(" **Not enough.**"));
			}
		}
		return Body;
	}
}

namespace AssetMover
{
	int32 RunBatchPlan(const FString& ManifestPath)
	{
		FAssetMoverBatch Batch;
		if (!LoadJson(Batch, ManifestPath) || Batch.Jobs.IsEmpty())
		{
			UE_LOG(LogAssetMover, Error, TEXT("Could not read a batch with at least one job from %s."), *ManifestPath);
			return 1;
		}

		TMap<FString, bool> ExistsCache;
		TMap<FString, int64> BytesCache;
		TMap<FString, TArray<FString>> PackagesCache;
		int32 ImportReads = 0;
		constexpr int32 MaxImportReads = 4000;
		bool bImportCapHit = false;

		BatchPlan::FWorld World;
		FFileHelper::LoadFileToString(World.IniText, *GetDefaultEngineIniPath());
		World.BaseExists = [&ExistsCache](const FString& ContentPath)
		{
			if (const bool* Cached = ExistsCache.Find(ContentPath))
			{
				return *Cached;
			}
			FString Directory;
			const bool bExists = ContentPathToDirectory(ContentPath, Directory) && IFileManager::Get().DirectoryExists(*Directory);
			ExistsCache.Add(ContentPath, bExists);
			return bExists;
		};
		World.BaseBytes = [&BytesCache](const FString& ContentPath)
		{
			if (const int64* Cached = BytesCache.Find(ContentPath))
			{
				return *Cached;
			}
			FString Directory;
			const int64 Bytes = ContentPathToDirectory(ContentPath, Directory) ? GetDirStats(Directory).Bytes : 0;
			BytesCache.Add(ContentPath, Bytes);
			return Bytes;
		};
		World.ListPackages = [&PackagesCache](const FString& ContentPath)
		{
			if (const TArray<FString>* Cached = PackagesCache.Find(ContentPath))
			{
				return *Cached;
			}
			TArray<FString> Names;
			FString Directory;
			if (ContentPathToDirectory(ContentPath, Directory))
			{
				TArray<FString> Files;
				IFileManager::Get().FindFilesRecursive(Files, *Directory, TEXT("*"), true, false);
				for (const FString& File : Files)
				{
					FString PackageName;
					if (FPackageName::IsPackageFilename(File) && FPackageName::TryConvertFilenameToLongPackageName(File, PackageName))
					{
						Names.Add(PackageName);
					}
				}
			}
			PackagesCache.Add(ContentPath, Names);
			return Names;
		};
		World.GetImports = [&ImportReads, &bImportCapHit](const FString& PackageName)
		{
			TArray<FString> Imports;
			FString Filename;
			if (ImportReads >= MaxImportReads)
			{
				bImportCapHit = true;
				return Imports;
			}
			++ImportReads;
			FPackageReferences References;
			FString Error;
			if (FPackageName::DoesPackageExist(PackageName, &Filename) && ReadPackageReferences(Filename, PackageName, {}, References, Error))
			{
				for (const FName Import : References.Imports)
				{
					Imports.AddUnique(FPackageName::ObjectPathToPackageName(Import.ToString()));
				}
				for (const FName Soft : References.SoftPackages)
				{
					Imports.AddUnique(Soft.ToString());
				}
			}
			return Imports;
		};

		TArray<FAssetMoverJob> Jobs = Batch.Jobs;
		FAssetMoverBatchPlan Plan = BatchPlan::Simulate(Jobs, World);
		Plan.PlanId = MakeJobId();
		Plan.ManifestPath = ManifestPath;
		Plan.GeneratedUtc = UtcNow();
		if (bImportCapHit)
		{
			Plan.Warnings.Add(FString::Printf(TEXT("Only the first %d packages were read for cross-pack references; the check is incomplete."), MaxImportReads));
		}

		// One forecast for the whole batch: every job's backup stays, so backups add up across jobs.
		const UAssetMoverSettings* Settings = GetDefault<UAssetMoverSettings>();
		TArray<DiskSpace::FPhase> Phases;
		for (int32 Index = 0; Index < Jobs.Num(); ++Index)
		{
			if (Plan.Jobs[Index].Status == TEXT("conflict"))
			{
				continue;
			}
			DiskSpace::FMoveSizes Sizes;
			ContentPathToDirectory(Jobs[Index].Source, Sizes.SourceDir);
			ContentPathToDirectory(Jobs[Index].Destination, Sizes.DestinationDir);
			Sizes.BackupDir = Settings->GetBackupDirectory();
			Sizes.JobDir = GetJobsDirectory();
			Sizes.SourceBytes = Plan.Jobs[Index].SourceBytes;
			Sizes.ReplacedBytes = Plan.Jobs[Index].ReplacedBytes;
			Sizes.bBackup = Jobs[Index].bBackup || Jobs[Index].bReplaceExisting;
			Sizes.bReplace = Jobs[Index].bReplaceExisting;
			for (DiskSpace::FPhase& Phase : DiskSpace::BuildMovePhases(Sizes))
			{
				Phase.Name = FString::Printf(TEXT("Job %d: %s"), Index + 1, *Phase.Name);
				Phases.Add(MoveTemp(Phase));
			}
		}
		Plan.SpaceForecast = DiskSpace::Forecast(Phases, DiskSpace::ReserveBytesFromGigabytes(Settings->MinimumFreeSpaceGB));
		for (const FAssetMoverSpaceForecast& Forecast : Plan.SpaceForecast)
		{
			if (!Forecast.bSufficient)
			{
				Plan.Conflicts.Add(TEXT("Not enough free disk space: ") + DiskSpace::Describe(Forecast));
			}
		}
		Plan.bCanRun = Plan.Conflicts.IsEmpty();

		const FString Directory = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Plans")) / Plan.PlanId;
		IFileManager::Get().MakeDirectory(*Directory, true);
		const bool bSaved = SaveJson(Plan, Directory / TEXT("plan.json")) && WriteTextAtomically(Directory / TEXT("plan.md"), BatchPlan::RenderSummary(Plan));
		for (const FAssetMoverPlanJob& Job : Plan.Jobs)
		{
			UE_LOG(LogAssetMover, Display, TEXT("Job %d %s -> %s: %s"), Job.Index, *Job.Source, *Job.Destination, *Job.Status);
		}
		for (const FString& Conflict : Plan.Conflicts)
		{
			UE_LOG(LogAssetMover, Error, TEXT("Conflict: %s"), *Conflict);
		}
		for (const FString& Warning : Plan.Warnings)
		{
			UE_LOG(LogAssetMover, Warning, TEXT("%s"), *Warning);
		}
		for (const FAssetMoverSpaceForecast& Forecast : Plan.SpaceForecast)
		{
			UE_LOG(LogAssetMover, Display, TEXT("%s"), *DiskSpace::Describe(Forecast));
		}
		if (!bSaved)
		{
			UE_LOG(LogAssetMover, Error, TEXT("Could not write the plan in %s."), *Directory);
			return 1;
		}
		UE_LOG(LogAssetMover, Display, TEXT("Batch plan %s: %s. Plan: %s"), *Plan.PlanId, Plan.bCanRun ? TEXT("no conflicts") : TEXT("conflicts found"), *(Directory / TEXT("plan.json")));
		return Plan.bCanRun ? 0 : 1;
	}
}
