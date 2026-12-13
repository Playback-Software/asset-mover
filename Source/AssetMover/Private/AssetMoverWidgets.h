#pragma once

#include "CoreMinimal.h"
#include "AssetMoverText.h"
#include "AssetMoverTypes.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/SCompoundWidget.h"

class SVerticalBox;
struct FSlateBrush;

/**
 * Widgets shared by the progress window (standalone Slate, core style only) and the editor's Asset Mover tab.
 * They use only brushes and fonts the core style defines, so they look the same in both.
 */
namespace AssetMover::Widgets
{
	inline FText AsText(const FString& String)
	{
		return FText::FromString(String);
	}

	const FSlateBrush* GetSeverityIcon(Text::ESeverity Severity);
	const FSlateBrush* GetStageIcon(const FString& StageStatus, bool bCurrent);
	FSlateColor GetStatusColor(const FString& Status);

	/** A rounded panel background. */
	const FSlateBrush* GetPanelBrush();
	/** A darker, rounded background for callouts and lists. */
	const FSlateBrush* GetRecessedBrush();
	/** A small rounded pill for a status label. */
	const FSlateBrush* GetPillBrush();

	/** A status label such as "Moved, with warnings", in a coloured pill. */
	TSharedRef<SWidget> MakeStatusPill(const FString& Status, bool bInterrupted);
}

/** The steps of a run with their state: done, running, waiting, skipped, failed. */
class SAssetMoverStageList : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SAssetMoverStageList) : _ShowDetails(false) {}
		/** Show each finished step's detail line under it. */
		SLATE_ARGUMENT(bool, ShowDetails)
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs);

	/** Names in run order; statuses come from Stages (missing ones are waiting). */
	void SetStages(const TArray<FString>& Names, const TArray<FAssetMoverStage>& Stages, const FString& CurrentStage);

private:
	TSharedPtr<SVerticalBox> Box;
	bool bShowDetails = false;
};

/** What a run found: one row per finding, with an expandable list of the files it concerns. */
class SAssetMoverFindings : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SAssetMoverFindings) {}
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs);
	void SetFindings(const TArray<AssetMover::Text::FFinding>& Findings);

private:
	TSharedPtr<SVerticalBox> Box;
};
