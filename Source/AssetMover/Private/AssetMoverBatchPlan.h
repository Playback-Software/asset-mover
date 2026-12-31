#pragma once

#include "CoreMinimal.h"
#include "AssetMoverTypes.h"

/**
 * Plans a batch manifest without touching the project. The jobs are simulated in order against a virtual layout (the folders on
 * disk now, with each earlier job's move applied), so a plan can say that job 3 wants a folder job 1 already moved away, that two
 * jobs fill one destination, or that a redirect would chain. Nothing is written except the plan itself, which is kept apart from
 * batch runs and their checkpoints.
 */
namespace AssetMover::BatchPlan
{
	/** What the planner asks the project. Callbacks keep the simulation free of disk and engine state, so it can be tested. */
	struct FWorld
	{
		/** The current text of Config/DefaultEngine.ini, for redirect conflicts. */
		FString IniText;
		/** The folder for this content path (content, actor or object root) exists now. */
		TFunction<bool(const FString& ContentPath)> BaseExists;
		/** Bytes under the folder for this content path now; 0 when it does not exist. */
		TFunction<int64(const FString& ContentPath)> BaseBytes;
		/** Package names under a content path now. Optional: without it cross-pack references are not checked. */
		TFunction<TArray<FString>(const FString& ContentPath)> ListPackages;
		/** Package names a package imports (hard and soft). Optional. */
		TFunction<TArray<FString>(const FString& PackageName)> GetImports;
		/** Why a job cannot be run at all (invalid paths), or empty. Optional: defaults to ValidateMove. */
		TFunction<FString(const FAssetMoverJob& Job)> ValidateJob;
	};

	/** The folders a job touches: content, actor files, object files. */
	TArray<FString> GetRoots(const FString& ContentPath);

	/** Whether Path (one of a job's roots, by RootIndex 0..2) would exist just before job number Limit runs. */
	bool ExistsBefore(const TArray<FAssetMoverJob>& Jobs, int32 Limit, const FString& Path, int32 RootIndex, const FWorld& World);
	int64 BytesBefore(const TArray<FAssetMoverJob>& Jobs, int32 Limit, const FString& Path, int32 RootIndex, const FWorld& World);

	/** Runs the simulation. Redirect and space forecasts are included; the plan is blocked (bCanRun false) by any conflict. */
	FAssetMoverBatchPlan Simulate(const TArray<FAssetMoverJob>& Jobs, const FWorld& World);

	/** plan.md text. */
	FString RenderSummary(const FAssetMoverBatchPlan& Plan);
}

namespace AssetMover
{
	/**
	 * -PlanBatch=<manifest.json>: reads the manifest, plans it against this project, writes Saved/AssetMover/Plans/<PlanId>/plan.json
	 * and plan.md, and logs the summary. Returns 0 when the batch has no conflicts, 1 otherwise.
	 */
	int32 RunBatchPlan(const FString& ManifestPath);
}
