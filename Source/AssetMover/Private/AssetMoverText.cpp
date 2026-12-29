#include "AssetMoverText.h"

#include "AssetMoverCore.h"

namespace AssetMover::Text
{
	FString WorkerTimeout(const FString& Label, const FString& InLogPath, double LimitSeconds, bool bLogOnly)
	{
		const FString Duration = LimitSeconds < 60.0 ? FString::Printf(TEXT("%.1f seconds"), LimitSeconds)
			: LimitSeconds == 60.0 ? TEXT("1 minute") : FString::Printf(TEXT("%.0f minutes"), LimitSeconds / 60.0);
		const FString Reason = bLogOnly
			? FString::Printf(TEXT("It ran for %s with log activity alone."), *Duration)
			: FString::Printf(TEXT("There was no package progress or log growth for %s."), *Duration);
		return FString::Printf(TEXT("Worker %s timed out. %s Check %s before resuming. For slow work, increase -WorkerStallMinutes."),
			*Label, *Reason, *InLogPath);
	}

	namespace
	{
		const FAssetMoverStage* FindStage(const TArray<FAssetMoverStage>& Stages, const TCHAR* Name)
		{
			return Stages.FindByPredicate([Name](const FAssetMoverStage& Stage) { return Stage.Name == Name; });
		}

		bool IsStageDone(const TArray<FAssetMoverStage>& Stages, const TCHAR* Name)
		{
			const FAssetMoverStage* Stage = FindStage(Stages, Name);
			return Stage && (Stage->Status == TEXT("done") || Stage->Status == TEXT("skipped"));
		}

		bool IsStageStarted(const TArray<FAssetMoverStage>& Stages, const TCHAR* Name)
		{
			// Pending, skipped and stopped-before-it-began stages did nothing (StageNeverStarted).
			const FAssetMoverStage* Stage = FindStage(Stages, Name);
			return Stage && !StageNeverStarted(*Stage);
		}

		/** The move's stages, without the Rollback stage a rollback adds to the same list. */
		TArray<FAssetMoverStage> GetMoveStages(const TArray<FAssetMoverStage>& Stages)
		{
			return Stages.FilterByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name != TEXT("Rollback"); });
		}

		/** Where a rollback parks the files it replaces. */
		FString GetRollbackParkedDir(const FAssetMoverReport& Report)
		{
			return GetJobDirectory(Report.Job.JobId) / TEXT("rollback/Previous");
		}

		/** The stage that failed, or the one that was running when the run stopped. */
		const FAssetMoverStage* FindStoppedStage(const TArray<FAssetMoverStage>& Stages)
		{
			for (const FAssetMoverStage& Stage : Stages)
			{
				if (Stage.Status == TEXT("failed") || Stage.Status == TEXT("running") || Stage.Status == TEXT("stopped"))
				{
					return &Stage;
				}
			}
			return nullptr;
		}

		/** "Pkg (result: message)" -> package name and message. "Map: the map did not load, ..." -> map and the rest. */
		void SplitItem(const FString& Item, FString& OutPackage, FString& OutMessage)
		{
			int32 Paren = INDEX_NONE;
			Item.FindChar(TEXT('('), Paren);
			const int32 Colon = Item.Find(TEXT(": "));
			if (Paren != INDEX_NONE && (Colon == INDEX_NONE || Paren < Colon))
			{
				OutPackage = Item.Left(Paren).TrimStartAndEnd();
				OutMessage = Item.Mid(Paren + 1).TrimStartAndEnd();
				OutMessage.RemoveFromEnd(TEXT(")"));
				// "skipped_errors: Needs ..." -> "Needs ..."
				FString Result, Message;
				if (OutMessage.Split(TEXT(": "), &Result, &Message) && !Result.Contains(TEXT(" ")))
				{
					OutMessage = Message;
				}
			}
			else if (Colon != INDEX_NONE)
			{
				OutPackage = Item.Left(Colon).TrimStartAndEnd();
				OutMessage = Item.Mid(Colon + 2).TrimStartAndEnd();
			}
			else
			{
				OutPackage = Item.TrimStartAndEnd();
				OutMessage.Reset();
			}
		}

		/** The map an actor file belongs to: actor files sit three folders below their map's actor folder. */
		FString GetMapOfActorFile(const FString& ActorPackage)
		{
			const FString Marker = TEXT("/__ExternalActors__/");
			const int32 At = ActorPackage.Find(Marker);
			if (At == INDEX_NONE)
			{
				return FString();
			}
			TArray<FString> Parts;
			ActorPackage.Mid(At + Marker.Len()).ParseIntoArray(Parts, TEXT("/"));
			if (Parts.Num() < 4)
			{
				return FString();
			}
			Parts.SetNum(Parts.Num() - 3);
			return ActorPackage.Left(At) + TEXT("/") + FString::Join(Parts, TEXT("/"));
		}

		/** "Needs /Game/Pack/Blueprints/BP_Torch, which is not in the project." -> "BP_Torch". */
		FString GetNeededName(const FString& Message)
		{
			if (!Message.StartsWith(TEXT("Needs ")))
			{
				return FString();
			}
			FString Needed = Message.Mid(6);
			Needed.Split(TEXT(","), &Needed, nullptr);
			return ShortName(Needed.TrimStartAndEnd());
		}

		FString Plural(int32 Count, const TCHAR* One, const TCHAR* Many)
		{
			return FString::Printf(TEXT("%s %s"), *FText::AsNumber(Count).ToString(), Count == 1 ? One : Many);
		}

		FString JoinLimited(const TArray<FString>& Names, int32 Limit)
		{
			TArray<FString> Shown(Names.GetData(), FMath::Min(Limit, Names.Num()));
			FString Joined = FString::Join(Shown, TEXT(", "));
			if (Names.Num() > Limit)
			{
				Joined += FString::Printf(TEXT(" and %d more"), Names.Num() - Limit);
			}
			return Joined;
		}
	}

	const TArray<FString>& GetMoveStageNames()
	{
		static const TArray<FString> Names =
		{
			TEXT("WaitForEditor"), TEXT("Preflight"), TEXT("Backup"), TEXT("ClearDestination"), TEXT("Move"),
			TEXT("Redirect"), TEXT("ResaveAssets"), TEXT("RehomeActors"), TEXT("ResaveMaps"), TEXT("Verify"),
		};
		return Names;
	}

	const TArray<FString>& GetRollbackStageNames()
	{
		static const TArray<FString> Names = { TEXT("WaitForEditor"), TEXT("Rollback") };
		return Names;
	}

	bool IsRollback(const FAssetMoverReport& Report)
	{
		return Report.Status == TEXT("rolled_back") || IsStageStarted(Report.Stages, TEXT("Rollback"));
	}

	FString GetStageLabel(const FString& StageName)
	{
		static const TMap<FString, FString> Labels =
		{
			{ TEXT("WaitForEditor"), TEXT("Wait for the editor to close") },
			{ TEXT("Preflight"), TEXT("Check the move") },
			{ TEXT("Backup"), TEXT("Back up") },
			{ TEXT("ClearDestination"), TEXT("Remove the previous version") },
			{ TEXT("Move"), TEXT("Move files") },
			{ TEXT("Redirect"), TEXT("Add redirects") },
			{ TEXT("ResaveAssets"), TEXT("Resave assets") },
			{ TEXT("RehomeActors"), TEXT("Update actor files") },
			{ TEXT("ResaveMaps"), TEXT("Resave maps") },
			{ TEXT("Verify"), TEXT("Verify") },
			{ TEXT("Rollback"), TEXT("Restore from backup") },
		};
		const FString* Label = Labels.Find(StageName);
		return Label ? *Label : StageName;
	}

	FString GetStatusLabel(const FString& Status)
	{
		static const TMap<FString, FString> Labels =
		{
			{ TEXT("running"), TEXT("Running") },
			{ TEXT("succeeded"), TEXT("Moved") },
			{ TEXT("succeeded_with_warnings"), TEXT("Moved, with warnings") },
			{ TEXT("failed"), TEXT("Stopped with an error") },
			{ TEXT("blocked"), TEXT("Didn't start") },
			{ TEXT("stopped"), TEXT("Stopped") },
			{ TEXT("dry_run"), TEXT("Checked, nothing moved") },
			{ TEXT("rolled_back"), TEXT("Restored from backup") },
			{ TEXT("interrupted"), TEXT("Interrupted") },
		};
		const FString* Label = Labels.Find(Status);
		return Label ? *Label : Status;
	}

	bool IsFinishedStatus(const FString& Status)
	{
		return Status != TEXT("running");
	}

	FString ShortName(const FString& PackageName)
	{
		FString Name = PackageName;
		int32 Dot = INDEX_NONE;
		if (Name.FindLastChar(TEXT('.'), Dot) && Name.Find(TEXT("/"), ESearchCase::CaseSensitive, ESearchDir::FromEnd) < Dot)
		{
			Name.LeftInline(Dot);
		}
		int32 Slash = INDEX_NONE;
		return Name.FindLastChar(TEXT('/'), Slash) ? Name.Mid(Slash + 1) : Name;
	}

	FString FormatBytes(int64 Bytes)
	{
		if (Bytes >= 1024ll * 1024 * 1024)
		{
			return FString::Printf(TEXT("%.1f GB"), Bytes / (1024.0 * 1024.0 * 1024.0));
		}
		if (Bytes >= 1024ll * 1024)
		{
			return FString::Printf(TEXT("%.0f MB"), Bytes / (1024.0 * 1024.0));
		}
		return FString::Printf(TEXT("%.0f KB"), FMath::Max<int64>(Bytes, 0) / 1024.0);
	}

	TArray<FFinding> DescribeFindings(const FAssetMoverReport& Report)
	{
		TArray<FFinding> Findings;
		const bool bRestore = IsRollback(Report);

		if (!Report.Errors.IsEmpty() && Report.Status != TEXT("succeeded") && Report.Status != TEXT("succeeded_with_warnings") && Report.Status != TEXT("rolled_back"))
		{
			FFinding& Finding = Findings.AddDefaulted_GetRef();
			Finding.Severity = ESeverity::Error;
			Finding.Title = Report.Errors[0];
			Finding.Detail = Report.Errors.Num() > 1 ? FString::Printf(TEXT("%d more problems are in the list."), Report.Errors.Num() - 1) : FString();
			if (Report.Errors.Num() > 1)
			{
				Finding.Items = Report.Errors;
			}
		}
		if (bRestore)
		{
			return Findings;
		}

		// Actor files that could not be rewritten, one finding per map.
		struct FMapGroup
		{
			TArray<FString> Items;
			TArray<FString> Needed;
			bool bAllMissingSomething = true;
		};
		TMap<FString, FMapGroup> ByMap;
		TArray<FString> MapOrder;
		for (const FString& Entry : Report.ActorFilesNotRehomed)
		{
			FString Package, Message;
			SplitItem(Entry, Package, Message);
			if (Message.StartsWith(TEXT("the map did not load")))
			{
				FFinding& Finding = Findings.AddDefaulted_GetRef();
				Finding.Severity = ESeverity::Error;
				Finding.Title = FString::Printf(TEXT("%s didn't load, so its actor files weren't updated"), *ShortName(Package));
				Finding.Detail = TEXT("The map will open empty at its new path. Open the map's log in the job folder to see why it failed to load, then resume or restore from the backup.");
				Finding.Items.Add(Entry);
				continue;
			}
			const FString Map = GetMapOfActorFile(Package);
			if (!ByMap.Contains(Map))
			{
				MapOrder.Add(Map);
			}
			FMapGroup& Group = ByMap.FindOrAdd(Map);
			const FString Needed = GetNeededName(Message);
			Group.bAllMissingSomething &= !Needed.IsEmpty();
			if (!Needed.IsEmpty())
			{
				Group.Needed.AddUnique(Needed);
			}
			Group.Items.Add(Message.IsEmpty() ? ShortName(Package) : FString::Printf(TEXT("%s: %s"), *ShortName(Package), *Message));
		}
		for (const FString& Map : MapOrder)
		{
			const FMapGroup& Group = ByMap[Map];
			FFinding& Finding = Findings.AddDefaulted_GetRef();
			Finding.Severity = ESeverity::Warning;
			const FString Where = Map.IsEmpty() ? FString(TEXT("their map")) : ShortName(Map);
			Finding.Title = FString::Printf(TEXT("%s won't appear in %s"), *Plural(Group.Items.Num(), TEXT("actor"), TEXT("actors")), *Where);
			Finding.Detail = Group.bAllMissingSomething
				? FString::Printf(TEXT("What they need isn't in the project (%s), so they were already missing before the move. The rest of the map is fine."), *JoinLimited(Group.Needed, 4))
				: TEXT("Their files reported problems when loading, so they couldn't be updated for the new folder. The list shows what each one reported.");
			Finding.Items = Group.Items;
		}

		for (const FAssetMoverMapResult& Map : Report.Maps)
		{
			if (Map.bRestored)
			{
				FFinding& Finding = Findings.AddDefaulted_GetRef();
				Finding.Severity = ESeverity::Warning;
				Finding.Title = FString::Printf(TEXT("%s was put back as it was before its resave"), *ShortName(Map.PackageName));
				Finding.Detail = TEXT("Its resave reported problems that could mean lost data, so the map and its actor files were restored. It still opens through the redirect.");
				Finding.Items.Add(Map.LogPath);
			}
		}

		if (!Report.CrashedPackages.IsEmpty())
		{
			FFinding& Finding = Findings.AddDefaulted_GetRef();
			Finding.Severity = ESeverity::Warning;
			Finding.Title = FString::Printf(TEXT("%s crashed a worker process"), *Plural(Report.CrashedPackages.Num(), TEXT("asset"), TEXT("assets")));
			Finding.Detail = TEXT("They were left out of the later steps (if a save had already started, its snapshot was restored; otherwise the file was not saved). Check them in the editor.");
			Finding.Items = Report.CrashedPackages;
		}

		if (!Report.VerifyCrashedPackages.IsEmpty())
		{
			FFinding& Finding = Findings.AddDefaulted_GetRef();
			Finding.Severity = ESeverity::Warning;
			Finding.Title = FString::Printf(TEXT("%s crashed verification"), *Plural(Report.VerifyCrashedPackages.Num(), TEXT("asset"), TEXT("assets")));
			Finding.Detail = TEXT("Verification did not finish for these assets, so their post-move load was not confirmed. Check them in the editor.");
			Finding.Items = Report.VerifyCrashedPackages;
		}

		if (!Report.PackagesNotResaved.IsEmpty())
		{
			FFinding& Finding = Findings.AddDefaulted_GetRef();
			Finding.Severity = ESeverity::Warning;
			Finding.Title = FString::Printf(TEXT("%s kept their original files"), *Plural(Report.PackagesNotResaved.Num(), TEXT("asset"), TEXT("assets")));
			Finding.Detail = TEXT("They reported problems when loading, usually something they reference that isn't in the project, so they weren't saved again. They still load through the redirect.");
			Finding.Items = Report.PackagesNotResaved;
		}

		if (!Report.VerifyProblems.IsEmpty())
		{
			FFinding& Finding = Findings.AddDefaulted_GetRef();
			Finding.Severity = ESeverity::Warning;
			Finding.Title = FString::Printf(TEXT("%s had problems loading after the move"), *Plural(Report.VerifyProblems.Num(), TEXT("asset"), TEXT("assets")));
			Finding.Detail = TEXT("Check them in the editor. Problems they already had before the move show up here too.");
			Finding.Items = Report.VerifyProblems;
		}

		for (const FString& Warning : Report.Warnings)
		{
			// Covered by the findings above.
			if (Warning.StartsWith(TEXT("The resave of ")) || Warning.Contains(TEXT("crashed a worker")) || Warning.Contains(TEXT("crashed the verify worker")))
			{
				continue;
			}
			FFinding& Finding = Findings.AddDefaulted_GetRef();
			Finding.Severity = ESeverity::Warning;
			Finding.Title = Warning;
		}

		if (Report.OldPathFiles > 0)
		{
			FFinding& Finding = Findings.AddDefaulted_GetRef();
			Finding.Severity = ESeverity::Info;
			Finding.Title = FString::Printf(TEXT("%s still mention the old path as text"), *Plural(Report.OldPathFiles, TEXT("file"), TEXT("files")));
			Finding.Detail = TEXT("For example import source paths. The permanent redirect covers them; nothing to do.");
			Finding.Items = Report.OldPathSamples;
		}

		Findings.StableSort([](const FFinding& A, const FFinding& B) { return A.Severity > B.Severity; });
		return Findings;
	}

	FString GetHeadline(const FAssetMoverReport& Report, bool bInterrupted)
	{
		const FString& Source = Report.Job.Source;
		const FString& Destination = Report.Job.Destination;
		const FString& Status = Report.Status;
		const TArray<FAssetMoverStage> MoveStages = GetMoveStages(Report.Stages);
		const FAssetMoverStage* Stopped = FindStoppedStage(MoveStages);
		const FString StoppedLabel = Stopped ? GetStageLabel(Stopped->Name) : FString();

		if (Status == TEXT("succeeded"))
		{
			return FString::Printf(TEXT("Moved %s to %s."), *Source, *Destination);
		}
		if (Status == TEXT("succeeded_with_warnings"))
		{
			const int32 Count = DescribeFindings(Report).FilterByPredicate([](const FFinding& Finding) { return Finding.Severity != ESeverity::Info; }).Num();
			return FString::Printf(TEXT("Moved %s to %s, with %s to look at."), *Source, *Destination, *Plural(Count, TEXT("thing"), TEXT("things")));
		}
		if (Status == TEXT("dry_run"))
		{
			return FString::Printf(TEXT("Checked %s: it can move to %s. Nothing was changed."), *Source, *Destination);
		}
		if (Status == TEXT("blocked"))
		{
			return FString::Printf(TEXT("The move of %s didn't start."), *Source);
		}
		if (Status == TEXT("rolled_back"))
		{
			return FString::Printf(TEXT("Put %s back from the backup."), *Source);
		}
		if (IsRollback(Report))
		{
			return Status == TEXT("running") && !bInterrupted
				? FString::Printf(TEXT("Putting %s back from the backup."), *Source)
				: FString::Printf(TEXT("Putting %s back from the backup stopped before it finished."), *Source);
		}
		if (Status == TEXT("stopped"))
		{
			return FString::Printf(TEXT("The move of %s was stopped before \"%s\"."), *Source, *StoppedLabel);
		}
		if (Status == TEXT("running"))
		{
			return bInterrupted
				? FString::Printf(TEXT("The move of %s was interrupted%s."), *Source, StoppedLabel.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(" during \"%s\""), *StoppedLabel))
				: FString::Printf(TEXT("Moving %s to %s."), *Source, *Destination);
		}
		return FString::Printf(TEXT("The move of %s stopped%s."), *Source, StoppedLabel.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(" during \"%s\""), *StoppedLabel));
	}

	FString GetProjectState(const FAssetMoverReport& Report, bool bInterrupted)
	{
		const FString& Status = Report.Status;
		if (Status == TEXT("succeeded") || Status == TEXT("succeeded_with_warnings") || Status == TEXT("dry_run") || Status == TEXT("rolled_back")
			|| (Status == TEXT("running") && !bInterrupted))
		{
			return FString();
		}

		const FString Backup = !Report.BackupDir.IsEmpty() && IsStageDone(Report.Stages, TEXT("Backup"))
			? FString::Printf(TEXT(" The backup is at %s."), *Report.BackupDir)
			: FString();

		if (IsRollback(Report))
		{
			return FString::Printf(TEXT("Nothing was deleted: files the restore had already replaced are kept in %s. Fix the problem above, then choose Restore from backup again to finish."),
				*GetRollbackParkedDir(Report));
		}
		if (!IsStageStarted(Report.Stages, TEXT("Move")) && !IsStageStarted(Report.Stages, TEXT("ClearDestination")))
		{
			return Status == TEXT("blocked")
				? TEXT("Nothing was changed; your project is as it was. Fix the problem above, then start the move again.")
				: FString::Printf(TEXT("Nothing was moved yet; your project is as it was.%s Resume to carry on."), *Backup);
		}
		if (!IsStageDone(Report.Stages, TEXT("Move")))
		{
			return FString::Printf(TEXT("The move stopped while folders were being moved, so the pack is split between %s and %s.%s Resume finishes the move."),
				*Report.Job.Source, *Report.Job.Destination, *Backup);
		}
		const bool bRedirect = IsStageDone(Report.Stages, TEXT("Redirect"));
		return FString::Printf(TEXT("The files are at %s%s.%s Resume to finish the remaining steps%s."),
			*Report.Job.Destination,
			bRedirect ? TEXT(" and the redirect is in place, so old references still work") : TEXT(", but the redirect isn't in place yet, so references to the old path are broken until you resume"),
			*Backup,
			Backup.IsEmpty() ? TEXT("") : TEXT(", or restore from the backup to put everything back"));
	}

	FString GetResultSummary(const FAssetMoverReport& Report)
	{
		if (Report.Status == TEXT("rolled_back"))
		{
			return FString::Printf(TEXT("The redirects this move added are removed. The files that were at the new path are kept in %s; delete them once you're sure you don't need them."),
				*GetRollbackParkedDir(Report));
		}
		if (Report.Status != TEXT("succeeded") && Report.Status != TEXT("succeeded_with_warnings"))
		{
			return FString();
		}
		FString Summary = FString::Printf(TEXT("%s saved at the new path."), *Plural(Report.PackagesResaved, TEXT("asset"), TEXT("assets")));
		if (!Report.Maps.IsEmpty())
		{
			int32 ResavedMaps = 0;
			for (const FAssetMoverMapResult& Map : Report.Maps)
			{
				ResavedMaps += Map.bRestored ? 0 : 1;
			}
			const int32 RestoredMaps = Report.Maps.Num() - ResavedMaps;
			Summary += FString::Printf(TEXT(" %s resaved"), *Plural(ResavedMaps, TEXT("map"), TEXT("maps")));
			if (RestoredMaps > 0)
			{
				Summary += FString::Printf(TEXT(" (%d put back)"), RestoredMaps);
			}
			Summary += Report.ActorFilesRehomed > 0 ? FString::Printf(TEXT(", and %s updated for them."), *Plural(Report.ActorFilesRehomed, TEXT("actor file"), TEXT("actor files"))) : FString(TEXT("."));
		}
		if (Report.VerifiedPackages > 0)
		{
			Summary += FString::Printf(TEXT(" Checked afterwards: %s %s."), *Plural(Report.VerifiedPackages, TEXT("package"), TEXT("packages")),
				Report.VerifyProblems.IsEmpty() ? TEXT("load cleanly") : TEXT("checked, with problems listed below"));
		}
		return Summary;
	}

	bool CanResume(const FAssetMoverReport& Report, bool bInterrupted)
	{
		const FString& Status = Report.Status;
		// A rollback that started can only be finished as a rollback.
		return !IsRollback(Report)
			&& (Status == TEXT("failed") || Status == TEXT("blocked") || Status == TEXT("stopped") || (Status == TEXT("running") && bInterrupted));
	}

	bool CanRestore(const FAssetMoverReport& Report, FString* OutWhyNot)
	{
		auto No = [OutWhyNot](const TCHAR* Why)
		{
			if (OutWhyNot)
			{
				*OutWhyNot = Why;
			}
			return false;
		};
		if (Report.Status == TEXT("rolled_back"))
		{
			return No(TEXT("This move was already put back."));
		}
		if (!IsStageStarted(Report.Stages, TEXT("Move")) && !IsStageStarted(Report.Stages, TEXT("ClearDestination")))
		{
			return No(TEXT("Nothing was moved, so there is nothing to put back."));
		}
		if (!Report.Job.bBackup || Report.BackupDir.IsEmpty() || !IsStageDone(Report.Stages, TEXT("Backup")))
		{
			return No(TEXT("This move has no backup."));
		}
		if (!IFileManager::Get().DirectoryExists(*(Report.BackupDir / TEXT("Source"))))
		{
			return No(TEXT("The backup folder is gone."));
		}
		return true;
	}
}
