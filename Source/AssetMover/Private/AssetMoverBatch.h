#pragma once

#include "AssetMoverPipeline.h"

namespace AssetMover
{
	int32 RunBatch(const FString& ManifestPath, const FString& ResumeId, FAssetMoverRunOptions Options);
}
