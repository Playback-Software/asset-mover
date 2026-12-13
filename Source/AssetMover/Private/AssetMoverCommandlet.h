#pragma once

#include "CoreMinimal.h"
#include "Commandlets/Commandlet.h"
#include "AssetMoverCommandlet.generated.h"

/**
 * UnrealEditor-Cmd <Project>.uproject -run=AssetMover ...
 *
 *   -Source=/Game/Pack -Destination=/Game/ThirdParty/Pack [-Replace] [-NoBackup] [-DryRun] [-Relaunch] [-IgnoreRunningEditors]
 *   -Job=<path to job.json> | -Resume=<JobId>    run or resume a saved job
 *     [-Retry]                                    also redo actor files not rewritten and maps put back, then Verify
 *   -ScanOrphans [-Quarantine]                    list (and optionally quarantine) actor files no map owns
 *   -Worker=resave|verify -List=... -Report=...  internal: one child process of a job
 */
UCLASS()
class UAssetMoverCommandlet : public UCommandlet
{
	GENERATED_BODY()

public:
	UAssetMoverCommandlet();

	virtual int32 Main(const FString& Params) override;
};
