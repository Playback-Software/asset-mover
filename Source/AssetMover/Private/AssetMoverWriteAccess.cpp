#include "AssetMoverWriteAccess.h"

#include "AssetMoverCore.h"
#include "HAL/FileManager.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "ISourceControlState.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"

namespace AssetMover::WriteAccess
{
	namespace
	{
		constexpr int32 StateBatchSize = 400;
	}

	FString ToString(EAssetMoverSourceControlMode Mode)
	{
		switch (Mode)
		{
		case EAssetMoverSourceControlMode::Check: return TEXT("check");
		case EAssetMoverSourceControlMode::Require: return TEXT("require");
		case EAssetMoverSourceControlMode::Off:
		default: return TEXT("off");
		}
	}

	bool TryParseMode(const FString& Text, EAssetMoverSourceControlMode& OutMode)
	{
		const FString Trimmed = Text.TrimStartAndEnd().TrimQuotes();
		for (const EAssetMoverSourceControlMode Candidate : { EAssetMoverSourceControlMode::Off, EAssetMoverSourceControlMode::Check, EAssetMoverSourceControlMode::Require })
		{
			if (Trimmed.Equals(ToString(Candidate), ESearchCase::IgnoreCase))
			{
				OutMode = Candidate;
				return true;
			}
		}
		return false;
	}

	FString ToString(EChange Kind)
	{
		switch (Kind)
		{
		case EChange::Move: return TEXT("move");
		case EChange::Add: return TEXT("add");
		case EChange::Remove: return TEXT("remove");
		case EChange::Resave: return TEXT("resave");
		case EChange::ConfigEdit:
		default: return TEXT("config edit");
		}
	}

	bool NeedsWriteAccessToExistingFile(EChange Kind)
	{
		return Kind == EChange::Remove || Kind == EChange::Resave || Kind == EChange::ConfigEdit;
	}

	EState Classify(const FFileFacts& Facts, bool bProviderRequired)
	{
		if (Facts.bProviderAnswered && Facts.bCheckedOutByOther)
		{
			return EState::LockedElsewhere;
		}
		if (Facts.bExists && Facts.bReadOnlyOnDisk)
		{
			return EState::ReadOnly;
		}
		if (bProviderRequired && (!Facts.bProviderAnswered || Facts.bProviderUnknown))
		{
			return EState::Unknown;
		}
		return EState::Writable;
	}

	FGroups Group(const TArray<FFinding>& Findings)
	{
		FGroups Groups;
		for (const FFinding& Finding : Findings)
		{
			switch (Finding.State)
			{
			case EState::ReadOnly: Groups.ReadOnly.Add(Finding); break;
			case EState::LockedElsewhere: Groups.LockedElsewhere.Add(Finding); break;
			case EState::Unknown: Groups.Unknown.Add(Finding); break;
			case EState::Writable:
			default: ++Groups.Writable; break;
			}
		}
		return Groups;
	}

	FDecision Decide(const FGroups& Groups, EAssetMoverSourceControlMode Mode, bool bCheckWriteAccess, bool bProviderAvailable)
	{
		FDecision Decision;
		const bool bRequire = Mode == EAssetMoverSourceControlMode::Require;
		const bool bGate = bCheckWriteAccess || bRequire;

		if (Mode != EAssetMoverSourceControlMode::Off && !bProviderAvailable)
		{
			(bRequire ? Decision.Blockers : Decision.Warnings).Add(TEXT("Source control is not available, so the state of the files could not be read."));
		}

		TArray<FString> Hard;
		TArray<FString> Soft;
		for (const FFinding& Finding : Groups.ReadOnly)
		{
			const FString Line = FString::Printf(TEXT("%s is read-only and will be %s. Make it writable or check it out yourself first."), *Finding.Path,
				Finding.Kind == EChange::Remove ? TEXT("deleted") : Finding.Kind == EChange::Resave ? TEXT("resaved") : Finding.Kind == EChange::ConfigEdit ? TEXT("edited") : TEXT("changed"));
			((bGate && (bRequire || NeedsWriteAccessToExistingFile(Finding.Kind))) ? Hard : Soft).Add(Line);
		}
		for (const FFinding& Finding : Groups.LockedElsewhere)
		{
			const FString Who = Finding.Detail.IsEmpty() ? FString() : FString::Printf(TEXT(" (%s)"), *Finding.Detail);
			const FString Line = FString::Printf(TEXT("%s is checked out by someone else%s."), *Finding.Path, *Who);
			(bRequire ? Hard : Soft).Add(Line);
		}
		for (const FFinding& Finding : Groups.Unknown)
		{
			const FString Line = FString::Printf(TEXT("The source control state of %s is unknown."), *Finding.Path);
			(bRequire ? Hard : Soft).Add(Line);
		}
		Decision.Blockers.Append(Hard);
		Decision.Warnings.Append(Soft);
		return Decision;
	}

	FAssetMoverWriteAccessSummary Summarize(const FGroups& Groups, EAssetMoverSourceControlMode Mode, const FString& Provider, int32 MaxListed)
	{
		FAssetMoverWriteAccessSummary Summary;
		Summary.bChecked = true;
		Summary.SourceControl = ToString(Mode);
		Summary.Provider = Provider;
		Summary.Writable = Groups.Writable;
		auto Fill = [MaxListed](TArray<FString>& Target, const TArray<FFinding>& Findings)
		{
			for (const FFinding& Finding : Findings)
			{
				if (Target.Num() >= MaxListed)
				{
					break;
				}
				Target.Add(FString::Printf(TEXT("%s (%s)"), *Finding.Path, *ToString(Finding.Kind)));
			}
		};
		Fill(Summary.ReadOnly, Groups.ReadOnly);
		Fill(Summary.LockedElsewhere, Groups.LockedElsewhere);
		Fill(Summary.Unknown, Groups.Unknown);
		const int32 Cut = FMath::Max(0, Groups.ReadOnly.Num() - MaxListed) + FMath::Max(0, Groups.LockedElsewhere.Num() - MaxListed) + FMath::Max(0, Groups.Unknown.Num() - MaxListed);
		if (Cut > 0)
		{
			Summary.Notes.Add(FString::Printf(TEXT("%d more files are not listed here (the first %d of each group are)."), Cut, MaxListed));
		}
		return Summary;
	}

	TArray<FPlannedChange> BuildChangeSet(const TArray<TPair<FString, FString>>& SourceToDestination, const TArray<FString>& ReplacedFiles, const TArray<FString>& ConfigFiles)
	{
		TArray<FPlannedChange> Changes;
		for (const FString& Replaced : ReplacedFiles)
		{
			Changes.Add({ Replaced, EChange::Remove });
		}
		for (const TPair<FString, FString>& Pair : SourceToDestination)
		{
			Changes.Add({ Pair.Key, EChange::Move });
			Changes.Add({ Pair.Value, EChange::Add });
			if (FPaths::GetExtension(Pair.Value, true).Equals(TEXT(".uasset"), ESearchCase::IgnoreCase) || FPaths::GetExtension(Pair.Value, true).Equals(TEXT(".umap"), ESearchCase::IgnoreCase))
			{
				// The moved file is the one that is loaded and saved again, so it must be writable where it ends up.
				Changes.Add({ Pair.Key, EChange::Resave });
			}
		}
		for (const FString& Config : ConfigFiles)
		{
			Changes.Add({ Config, EChange::ConfigEdit });
		}
		return Changes;
	}

	void Inspect(const TArray<FPlannedChange>& Changes, EAssetMoverSourceControlMode Mode, TArray<FFinding>& OutFindings, bool& OutProviderAvailable, FString& OutProviderName)
	{
		OutFindings.Reset();
		OutProviderAvailable = false;
		OutProviderName = TEXT("none");
		IFileManager& Files = IFileManager::Get();

		ISourceControlProvider* Provider = nullptr;
		if (Mode != EAssetMoverSourceControlMode::Off)
		{
			if (FModuleManager::Get().IsModuleLoaded("SourceControl") || FModuleManager::Get().ModuleExists(TEXT("SourceControl")))
			{
				ISourceControlModule& Module = FModuleManager::LoadModuleChecked<ISourceControlModule>("SourceControl");
				if (Module.IsEnabled())
				{
					ISourceControlProvider& Candidate = Module.GetProvider();
					OutProviderName = Candidate.GetName().ToString();
					if (Candidate.IsAvailable())
					{
						Provider = &Candidate;
						OutProviderAvailable = true;
					}
					else
					{
						OutProviderName += TEXT(" (unavailable)");
					}
				}
				else
				{
					OutProviderName = TEXT("none");
				}
			}
		}

		// One query per distinct file, however many kinds of change touch it.
		TExactStringMap<TSharedPtr<ISourceControlState>> States;
		if (Provider)
		{
			TArray<FString> Paths;
			FExactStringSet Queued;
			for (const FPlannedChange& Change : Changes)
			{
				const FString Full = FPaths::ConvertRelativePathToFull(Change.Path);
				if (Files.FileExists(*Change.Path) && !Queued.Contains(Full))
				{
					Queued.Add(Full);
					Paths.Add(Full);
				}
			}
			for (int32 Start = 0; Start < Paths.Num(); Start += StateBatchSize)
			{
				TArray<FString> Batch;
				for (int32 Index = Start; Index < Paths.Num() && Index < Start + StateBatchSize; ++Index)
				{
					Batch.Add(Paths[Index]);
				}
				TArray<FSourceControlStateRef> Answers;
				// ForceUpdate asks the server for the current status. It reads; it never changes a file's state.
				if (Provider->GetState(Batch, Answers, EStateCacheUsage::ForceUpdate) == ECommandResult::Succeeded && Answers.Num() == Batch.Num())
				{
					for (int32 Index = 0; Index < Batch.Num(); ++Index)
					{
						States.Add(Batch[Index], Answers[Index]);
					}
				}
			}
		}

		const bool bProviderRequired = Mode != EAssetMoverSourceControlMode::Off;
		for (const FPlannedChange& Change : Changes)
		{
			FFileFacts Facts;
			Facts.bExists = Files.FileExists(*Change.Path);
			// Adds go to files that do not exist yet; a read-only folder is a separate, probe-based check, not made here.
			Facts.bReadOnlyOnDisk = Facts.bExists && Files.IsReadOnly(*Change.Path);
			FString Detail;
			if (const TSharedPtr<ISourceControlState>* State = States.Find(FPaths::ConvertRelativePathToFull(Change.Path)))
			{
				Facts.bProviderAnswered = State->IsValid();
				if (State->IsValid())
				{
					Facts.bProviderUnknown = (*State)->IsUnknown();
					FString Who;
					Facts.bCheckedOutByOther = (*State)->IsCheckedOutOther(&Who);
					Detail = Who;
				}
			}
			FFinding& Finding = OutFindings.AddDefaulted_GetRef();
			Finding.Path = Change.Path;
			Finding.Kind = Change.Kind;
			// A file that does not exist yet cannot be read-only or locked; whether the provider knows the new path does not matter.
			Finding.State = Facts.bExists ? Classify(Facts, bProviderRequired && Provider != nullptr) : EState::Writable;
			if (Facts.bExists && bProviderRequired && !Provider)
			{
				// Without a provider the file system is all there is: Decide reports the missing provider once.
				Finding.State = Classify(Facts, false);
			}
			Finding.Detail = Detail;
		}
	}
}
