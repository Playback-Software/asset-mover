#pragma once

#include "CoreMinimal.h"

namespace AssetMover
{
	/**
	 * Runs inside a child commandlet process. Loads each package in ListPath in order and, in "resave" mode,
	 * saves it with its current path. A package whose load logs an error (or a linker warning) is not saved,
	 * so a missing struct or class can never be baked into the file. Writes a FAssetMoverWorkerReport to
	 * ReportPath and appends "START <package>" to ProgressPath before each package, so a crash can be traced.
	 * Returns 0 when every package succeeded.
	 */
	int32 RunWorker(const FString& Mode, const FString& ListPath, const FString& ReportPath, const FString& ProgressPath,
		const FString& ScanRoot, const FString& Snapshot,
		const FString& SetAsideFrom = FString(), const FString& SetAsideTo = FString());
}
