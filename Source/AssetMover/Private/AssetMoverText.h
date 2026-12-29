#pragma once

#include "CoreMinimal.h"
#include "AssetMoverTypes.h"

/**
 * Plain-language descriptions of jobs, shared by the progress window, the editor's History tab and report.md, so all
 * three say the same thing. Internal stage names (ResaveAssets) stay in report.json and the logs for tools and agents.
 */
namespace AssetMover::Text
{
	/** Stage names in run order. */
	const TArray<FString>& GetMoveStageNames();
	/** WaitForEditor, then Rollback: what -Resume=<JobId> -Rollback runs. */
	const TArray<FString>& GetRollbackStageNames();

	/** The job is being, or has been, rolled back (Restore from backup). */
	bool IsRollback(const FAssetMoverReport& Report);

	/** "ResaveAssets" -> "Resave assets". Unknown names come back unchanged. */
	FString GetStageLabel(const FString& StageName);

	/** Why a worker was stopped and where to check its last activity. */
	FString WorkerTimeout(const FString& Label, const FString& InLogPath, double LimitSeconds, bool bLogOnly);

	/** "succeeded_with_warnings" -> "Moved, with warnings". */
	FString GetStatusLabel(const FString& Status);

	enum class ESeverity : uint8
	{
		Info,
		Warning,
		Error,
	};

	/** One thing worth telling the person about a finished run. */
	struct FFinding
	{
		ESeverity Severity = ESeverity::Info;
		/** One line, for example "16 actors won't appear in Castle_Demo". */
		FString Title;
		/** Why, and whether anything needs doing. */
		FString Detail;
		/** The affected files or packages, shown behind "Show list". */
		TArray<FString> Items;
	};

	/** What a run found, most serious first. */
	TArray<FFinding> DescribeFindings(const FAssetMoverReport& Report);

	/** One sentence: what happened. bInterrupted marks a run whose state says running but whose process is gone. */
	FString GetHeadline(const FAssetMoverReport& Report, bool bInterrupted = false);

	/** For a run that did not finish: what state the project is in now and what to do. Empty for a finished run. */
	FString GetProjectState(const FAssetMoverReport& Report, bool bInterrupted = false);

	/** For a finished move: what was done and checked, in one or two sentences. Empty when there is nothing to say. */
	FString GetResultSummary(const FAssetMoverReport& Report);

	/** A run that did not finish and can be run again from where it stopped. */
	bool CanResume(const FAssetMoverReport& Report, bool bInterrupted = false);

	/** The pack can be put back from this job's backup. OutWhyNot says why not when it cannot. */
	bool CanRestore(const FAssetMoverReport& Report, FString* OutWhyNot = nullptr);

	/** True for a status that means the run is over and nothing more will happen without a person. */
	bool IsFinishedStatus(const FString& Status);

	/** "Castle_Demo" from "/Game/ThirdParty/Castle/Maps/Castle_Demo". */
	FString ShortName(const FString& PackageName);

	/** "6.4 GB", "512 MB", "12 KB". */
	FString FormatBytes(int64 Bytes);
}
