#include "AssetMoverRetry.h"

#include "AssetMoverCore.h"
#include "AssetMoverText.h"
#include "Misc/PackageName.h"
#include "Misc/SecureHash.h"

namespace AssetMover::Retry
{
	TArray<FString> ParseSelectionFile(const FString& Text)
	{
		TArray<FString> Lines;
		Text.ParseIntoArrayLines(Lines, true);
		TArray<FString> Packages;
		for (const FString& Line : Lines)
		{
			const FString Trimmed = Line.TrimStartAndEnd();
			if (Trimmed.IsEmpty() || Trimmed.StartsWith(TEXT("#")) || Trimmed.StartsWith(TEXT("//")))
			{
				continue;
			}
			Packages.AddUnique(Trimmed);
		}
		return Packages;
	}

	FString ExtractDependency(const TArray<FString>& Messages)
	{
		static const FString Prefix = TEXT("Needs ");
		static const FString Suffix = TEXT(", which is not in the project.");
		for (const FString& Message : Messages)
		{
			if (Message.StartsWith(Prefix) && Message.EndsWith(Suffix))
			{
				return Message.Mid(Prefix.Len(), Message.Len() - Prefix.Len() - Suffix.Len());
			}
		}
		return FString();
	}

	FString CategoryForResult(const FString& Result, bool bMapItself)
	{
		if (bMapItself)
		{
			return TEXT("map_load_failed");
		}
		if (Result == TEXT("load_failed") || Result == TEXT("skipped_errors") || Result == TEXT("save_failed") || Result == TEXT("nothing_loaded")
			|| Result == TEXT("crashed") || Result == TEXT("invalid_path"))
		{
			return Result;
		}
		return TEXT("other");
	}

	FAssetMoverActorFailure MakeFailure(const FString& OwningMap, const FString& ActorPackage, const FString& Result, const TArray<FString>& Messages, bool bMapItself)
	{
		FAssetMoverActorFailure Failure;
		Failure.OwningMap = OwningMap;
		Failure.ActorPackage = bMapItself ? FString() : ActorPackage;
		Failure.Category = CategoryForResult(Result, bMapItself);
		Failure.Dependency = ExtractDependency(Messages);
		Failure.Detail = Messages.IsEmpty() ? Result : Messages[0];
		return Failure;
	}

	bool ValidateSelection(const FAssetMoverReport& Report, const FString& MapRequested, const TArray<FString>& RequestedActors,
		const TArray<FString>& DestinationMaps, TFunctionRef<bool(const FString& ActorPackage)> ActorFileExists,
		FAssetMoverActorRetrySelection& OutSelection, FString& OutError)
	{
		OutSelection = FAssetMoverActorRetrySelection();
		FString Map = NormalizeContentPath(MapRequested);
		const FString FromSource = RemapPackageName(Map, Report.Job.Source, Report.Job.Destination);
		if (!FromSource.IsEmpty())
		{
			Map = FromSource;
		}
		const FString* Known = DestinationMaps.FindByPredicate([&Map](const FString& Candidate) { return Candidate.Equals(Map, ESearchCase::IgnoreCase); });
		if (!Known)
		{
			OutError = FString::Printf(TEXT("%s is not a map of this job."), *Map);
			return false;
		}
		Map = *Known;

		const FString ActorRoot = GetExternalActorsPath(Map);
		TArray<const FAssetMoverActorFailure*> Recorded;
		for (const FAssetMoverActorFailure& Failure : Report.ActorFailures)
		{
			if (Failure.OwningMap.Equals(Map, ESearchCase::IgnoreCase))
			{
				Recorded.Add(&Failure);
			}
		}

		OutSelection.MapPackage = Map;
		if (RequestedActors.IsEmpty())
		{
			if (Recorded.IsEmpty())
			{
				OutError = FString::Printf(TEXT("No actor failures are recorded for %s in this job, so there is nothing to retry. Name actor files with -RetryActorsFile= to redo specific ones."), *Map);
				return false;
			}
			const bool bWholeMap = Recorded.ContainsByPredicate([](const FAssetMoverActorFailure* Failure) { return Failure->ActorPackage.IsEmpty(); });
			if (!bWholeMap)
			{
				for (const FAssetMoverActorFailure* Failure : Recorded)
				{
					OutSelection.ActorPackages.AddUnique(Failure->ActorPackage);
				}
			}
			return true;
		}

		TArray<FString> Rejected;
		for (const FString& Raw : RequestedActors)
		{
			const FString Actor = NormalizeContentPath(Raw);
			FText Reason;
			const bool bShapeOk = !Actor.Contains(TEXT("..")) && FPackageName::IsValidLongPackageName(Actor, true, &Reason);
			const bool bInMap = bShapeOk && IsUnderContentPath(Actor, ActorRoot) && !Actor.Equals(ActorRoot, ESearchCase::IgnoreCase);
			const bool bIsRecorded = bInMap && Recorded.ContainsByPredicate([&Actor](const FAssetMoverActorFailure* Failure)
				{ return Failure->ActorPackage.Equals(Actor, ESearchCase::IgnoreCase); });
			if (!bInMap || (!bIsRecorded && !ActorFileExists(Actor)))
			{
				Rejected.Add(Raw);
				continue;
			}
			OutSelection.ActorPackages.AddUnique(bIsRecorded
				? Recorded.FindByPredicate([&Actor](const FAssetMoverActorFailure* Failure) { return Failure->ActorPackage.Equals(Actor, ESearchCase::IgnoreCase); })[0]->ActorPackage
				: Actor);
		}
		if (!Rejected.IsEmpty())
		{
			OutError = FString::Printf(TEXT("%d requested package%s not an actor file of %s in this job: %s%s"), Rejected.Num(), Rejected.Num() == 1 ? TEXT(" is") : TEXT("s are"), *Map,
				*FString::Join(TArray<FString>(Rejected.GetData(), FMath::Min(Rejected.Num(), 5)), TEXT(", ")), Rejected.Num() > 5 ? TEXT(", ...") : TEXT(""));
			OutSelection = FAssetMoverActorRetrySelection();
			return false;
		}
		return !OutSelection.ActorPackages.IsEmpty();
	}

	bool ShouldRecordCrash(const FString& Mode, const FString& CrashedPackage, const FString& FirstPackage)
	{
		if (CrashedPackage.IsEmpty())
		{
			return false;
		}
		// In rehome mode, the first entry is the map itself; marking it crashed would skip its actors, map resave and verify.
		if (Mode.Equals(TEXT("rehome"), ESearchCase::IgnoreCase) && !FirstPackage.IsEmpty()
			&& CrashedPackage.Equals(FirstPackage, ESearchCase::IgnoreCase))
		{
			return false;
		}
		return true;
	}

	void MergeOutcome(TArray<FAssetMoverActorFailure>& InOutFailures, const FString& Map, const TArray<FString>& Attempted, const TArray<FAssetMoverActorFailure>& Remaining)
	{
		InOutFailures.RemoveAll([&](const FAssetMoverActorFailure& Failure)
		{
			if (!Failure.OwningMap.Equals(Map, ESearchCase::IgnoreCase))
			{
				return false;
			}
			if (Attempted.IsEmpty())
			{
				return true;
			}
			return !Failure.ActorPackage.IsEmpty() && Attempted.ContainsByPredicate([&Failure](const FString& Actor) { return Actor.Equals(Failure.ActorPackage, ESearchCase::IgnoreCase); });
		});
		InOutFailures.Append(Remaining);
	}
}

namespace AssetMover::ActorIdentity
{
	FString GetInventoryPath(const FString& JobDir, const FString& MapPackage, const FString& Phase)
	{
		const FTCHARToUTF8 Utf8(*MapPackage.ToLower());
		return JobDir / TEXT("actor-identity") / FString::Printf(TEXT("%s-%s.json"), *Phase, *FMD5::HashBytes(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length()));
	}

	FAssetMoverActorIdentityResult Diff(const FAssetMoverMapActorInventory& Before, const FAssetMoverMapActorInventory& After, const FString& DestinationMap)
	{
		FAssetMoverActorIdentityResult Result;
		Result.MapPackage = DestinationMap;
		Result.ActorsBefore = Before.Actors.Num();
		Result.ActorsAfter = After.Actors.Num();
		Result.bBaselineComplete = Before.bApplicable && Before.bComplete;

		auto Format = [](const FAssetMoverActorIdentity& Actor)
		{
			const FString Name = Actor.Label.IsEmpty() ? Actor.ActorPackage : Actor.Label;
			return Actor.ClassName.IsEmpty() ? FString::Printf(TEXT("%s (%s)"), *Actor.Guid, *Name)
				: FString::Printf(TEXT("%s (%s, %s)"), *Actor.Guid, *Name, *Actor.ClassName);
		};

		TMap<FString, const FAssetMoverActorIdentity*> BeforeByGuid;
		for (const FAssetMoverActorIdentity& Actor : Before.Actors)
		{
			if (!Actor.Guid.IsEmpty())
			{
				BeforeByGuid.Add(Actor.Guid.ToUpper(), &Actor);
			}
		}
		TMap<FString, int32> AfterCounts;
		TMap<FString, const FAssetMoverActorIdentity*> AfterByGuid;
		TArray<const FAssetMoverActorIdentity*> AfterHidden;
		int32 BeforeHidden = 0;
		for (const FAssetMoverActorIdentity& Actor : Before.Actors)
		{
			BeforeHidden += Actor.Guid.IsEmpty() ? 1 : 0;
		}
		for (const FAssetMoverActorIdentity& Actor : After.Actors)
		{
			if (Actor.Guid.IsEmpty())
			{
				// An actor file the registry cannot see has no descriptor, so no GUID; only more of them than before is news.
				AfterHidden.Add(&Actor);
				continue;
			}
			const FString Key = Actor.Guid.ToUpper();
			++AfterCounts.FindOrAdd(Key);
			AfterByGuid.Add(Key, &Actor);
		}

		if (AfterHidden.Num() > BeforeHidden)
		{
			Result.NewlyInvisible.Add(FString::Printf(TEXT("%d actor files are not visible to the map after the move, %d before (for example %s)"),
				AfterHidden.Num(), BeforeHidden, *AfterHidden[0]->ActorPackage));
		}
		if (!Before.bApplicable)
		{
			Result.Note = TEXT("The map was not a World Partition map before the move, so actor identity was not tracked.");
		}
		else if (!Before.bComplete)
		{
			Result.Note = TEXT("The inventory taken before the move is incomplete, so missing and unexpected actors cannot be told apart reliably.");
		}
		if (After.bApplicable && !After.bComplete)
		{
			Result.Note += (Result.Note.IsEmpty() ? TEXT("") : TEXT(" ")) + FString(TEXT("The inventory taken after the move is incomplete."));
		}

		for (const TPair<FString, const FAssetMoverActorIdentity*>& Pair : BeforeByGuid)
		{
			const FAssetMoverActorIdentity* const* Now = AfterByGuid.Find(Pair.Key);
			if (!Now)
			{
				Result.MissingGuids.Add(Format(*Pair.Value));
				continue;
			}
			if (Pair.Value->bVisible && !(*Now)->bVisible)
			{
				Result.NewlyInvisible.Add(Format(**Now));
			}
			if (Pair.Value->bLoadable && !(*Now)->bLoadable)
			{
				Result.NewlyUnloadable.Add(Format(**Now));
			}
		}
		// Unexpected GUIDs are only meaningful against a complete before-inventory.
		if (Result.bBaselineComplete)
		{
			for (const TPair<FString, const FAssetMoverActorIdentity*>& Pair : AfterByGuid)
			{
				if (!BeforeByGuid.Contains(Pair.Key))
				{
					Result.UnexpectedGuids.Add(Format(*Pair.Value));
				}
			}
		}
		for (const TPair<FString, int32>& Pair : AfterCounts)
		{
			if (Pair.Value > 1)
			{
				Result.DuplicateGuids.Add(FString::Printf(TEXT("%s (%d actors)"), *Pair.Key, Pair.Value));
			}
		}
		Result.MissingGuids.Sort();
		Result.UnexpectedGuids.Sort();
		Result.DuplicateGuids.Sort();
		Result.NewlyInvisible.Sort();
		Result.NewlyUnloadable.Sort();
		return Result;
	}

	bool HasProblems(const FAssetMoverActorIdentityResult& Result)
	{
		return !Result.MissingGuids.IsEmpty() || !Result.UnexpectedGuids.IsEmpty() || !Result.DuplicateGuids.IsEmpty()
			|| !Result.NewlyInvisible.IsEmpty() || !Result.NewlyUnloadable.IsEmpty() || (!Result.bBaselineComplete && !Result.Note.IsEmpty());
	}

	TArray<FString> Describe(const FAssetMoverActorIdentityResult& Result)
	{
		TArray<FString> Lines;
		const FString Name = Text::ShortName(Result.MapPackage);
		auto Add = [&](const TCHAR* Title, const TArray<FString>& Items)
		{
			if (!Items.IsEmpty())
			{
				Lines.Add(FString::Printf(TEXT("%s: %d %s, for example %s"), *Name, Items.Num(), Title, *Items[0]));
			}
		};
		Add(TEXT("actors missing after the move"), Result.MissingGuids);
		Add(TEXT("actors that were not there before"), Result.UnexpectedGuids);
		Add(TEXT("duplicate actor identities"), Result.DuplicateGuids);
		Add(TEXT("actors no longer visible to the map"), Result.NewlyInvisible);
		Add(TEXT("actors that no longer load"), Result.NewlyUnloadable);
		if (!Result.bBaselineComplete && !Result.Note.IsEmpty())
		{
			Lines.Add(FString::Printf(TEXT("%s: %s"), *Name, *Result.Note));
		}
		return Lines;
	}
}

namespace AssetMover::Diagnostics
{
	FString ClassifyActivity(double SecondsSincePackageProgress, double SecondsSinceLogGrowth)
	{
		if (SecondsSincePackageProgress < RecentSeconds)
		{
			return TEXT("package_progress");
		}
		return SecondsSinceLogGrowth < RecentSeconds ? TEXT("log_only") : TEXT("idle");
	}

	FAssetMoverWorkerDiagnostics Make(const FString& Worker, int64 ProcessId, double ElapsedSeconds, double SecondsSincePackageProgress,
		double SecondsSinceLogGrowth, double IdleLimitSeconds, double LogOnlyLimitSeconds, const FString& InLogPath)
	{
		FAssetMoverWorkerDiagnostics Diagnostics;
		Diagnostics.Worker = Worker;
		Diagnostics.ProcessId = ProcessId;
		Diagnostics.ElapsedSeconds = ElapsedSeconds;
		Diagnostics.SecondsSincePackageProgress = SecondsSincePackageProgress;
		Diagnostics.SecondsSinceLogGrowth = SecondsSinceLogGrowth;
		Diagnostics.Activity = ClassifyActivity(SecondsSincePackageProgress, SecondsSinceLogGrowth);
		Diagnostics.IdleLimitSeconds = IdleLimitSeconds;
		Diagnostics.LogOnlyLimitSeconds = LogOnlyLimitSeconds;
		Diagnostics.LogPath = InLogPath;
		return Diagnostics;
	}

	FString Describe(const FAssetMoverWorkerDiagnostics& Worker)
	{
		const TCHAR* Activity = Worker.Activity == TEXT("package_progress") ? TEXT("packages advancing")
			: Worker.Activity == TEXT("log_only") ? TEXT("only the log is growing") : TEXT("no activity");
		return FString::Printf(TEXT("%s: %s. Last package %.0f s ago, log %.0f s ago."), *Worker.Worker, Activity, Worker.SecondsSincePackageProgress, Worker.SecondsSinceLogGrowth);
	}
}
