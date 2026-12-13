#include "AssetMoverWidgets.h"

#include "Brushes/SlateRoundedBoxBrush.h"
#include "Styling/AppStyle.h"
#include "Styling/CoreStyle.h"
#include "Styling/StyleColors.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Images/SThrobber.h"
#include "Widgets/Input/SMultiLineEditableTextBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SExpandableArea.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"

namespace AssetMover::Widgets
{
	const FSlateBrush* GetSeverityIcon(Text::ESeverity Severity)
	{
		switch (Severity)
		{
		case Text::ESeverity::Error:
			return FAppStyle::GetBrush("Icons.ErrorWithColor");
		case Text::ESeverity::Warning:
			return FAppStyle::GetBrush("Icons.WarningWithColor");
		default:
			return FAppStyle::GetBrush("Icons.InfoWithColor");
		}
	}

	const FSlateBrush* GetStageIcon(const FString& StageStatus, bool bCurrent)
	{
		if (StageStatus == TEXT("done"))
		{
			return FAppStyle::GetBrush("Icons.SuccessWithColor");
		}
		if (StageStatus == TEXT("failed"))
		{
			return FAppStyle::GetBrush("Icons.ErrorWithColor");
		}
		if (StageStatus == TEXT("stopped"))
		{
			return FAppStyle::GetBrush("Icons.WarningWithColor");
		}
		if (StageStatus == TEXT("skipped"))
		{
			return FAppStyle::GetBrush("Icons.Minus");
		}
		return FAppStyle::GetBrush("Icons.BulletPoint");
	}

	FSlateColor GetStatusColor(const FString& Status)
	{
		if (Status == TEXT("succeeded") || Status == TEXT("rolled_back") || Status == TEXT("dry_run"))
		{
			return FStyleColors::Success;
		}
		if (Status == TEXT("succeeded_with_warnings") || Status == TEXT("stopped") || Status == TEXT("interrupted"))
		{
			return FStyleColors::Warning;
		}
		if (Status == TEXT("running"))
		{
			return FStyleColors::Primary;
		}
		return FStyleColors::Error;
	}

	const FSlateBrush* GetPanelBrush()
	{
		static const FSlateRoundedBoxBrush Brush(FStyleColors::Header, 6.f);
		return &Brush;
	}

	const FSlateBrush* GetRecessedBrush()
	{
		static const FSlateRoundedBoxBrush Brush(FStyleColors::Recessed, 6.f);
		return &Brush;
	}

	const FSlateBrush* GetPillBrush()
	{
		static const FSlateRoundedBoxBrush Brush(FLinearColor::White, 9.f);
		return &Brush;
	}

	TSharedRef<SWidget> MakeStatusPill(const FString& Status, bool bInterrupted)
	{
		const FString Shown = bInterrupted ? FString(TEXT("interrupted")) : Status;
		const FLinearColor Color = GetStatusColor(Shown).GetSpecifiedColor();
		return SNew(SBorder)
			.BorderImage(GetPillBrush())
			.BorderBackgroundColor(FLinearColor(Color.R, Color.G, Color.B, 0.22f))
			.Padding(FMargin(8.f, 2.f))
			.VAlign(VAlign_Center)
			[
				SNew(STextBlock)
				.Font(FCoreStyle::GetDefaultFontStyle("Bold", 9))
				.ColorAndOpacity(Color)
				.Text(FText::FromString(Text::GetStatusLabel(Shown)))
			];
	}
}

void SAssetMoverStageList::Construct(const FArguments& InArgs)
{
	bShowDetails = InArgs._ShowDetails;
	ChildSlot
	[
		SAssignNew(Box, SVerticalBox)
	];
}

void SAssetMoverStageList::SetStages(const TArray<FString>& Names, const TArray<FAssetMoverStage>& Stages, const FString& CurrentStage)
{
	Box->ClearChildren();
	for (const FString& Name : Names)
	{
		const FAssetMoverStage* Stage = Stages.FindByPredicate([&Name](const FAssetMoverStage& Item) { return Item.Name == Name; });
		const FString Status = Stage ? Stage->Status : FString(TEXT("pending"));
		const bool bRunning = Status == TEXT("running");
		const bool bCurrent = bRunning || Name == CurrentStage;
		const bool bPending = Status == TEXT("pending");

		TSharedRef<SWidget> Icon = bRunning
			? StaticCastSharedRef<SWidget>(SNew(SCircularThrobber).Radius(7.f).NumPieces(6).Period(0.9f))
			: StaticCastSharedRef<SWidget>(SNew(SImage)
				.Image(AssetMover::Widgets::GetStageIcon(Status, bCurrent))
				.ColorAndOpacity(bPending || Status == TEXT("skipped") ? FSlateColor::UseSubduedForeground() : FSlateColor::UseForeground()));

		TSharedRef<SVerticalBox> Labels = SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight()
			[
				SNew(STextBlock)
				.Font(bCurrent ? FCoreStyle::GetDefaultFontStyle("Bold", 10) : FCoreStyle::GetDefaultFontStyle("Regular", 10))
				.ColorAndOpacity(bPending || Status == TEXT("skipped") ? FSlateColor::UseSubduedForeground() : FSlateColor::UseForeground())
				.Text(FText::FromString(AssetMover::Text::GetStageLabel(Name)))
			];
		if (bShowDetails && Stage && !Stage->Detail.IsEmpty() && !bPending)
		{
			Labels->AddSlot().AutoHeight().Padding(0.f, 1.f, 0.f, 0.f)
			[
				SNew(STextBlock)
				.AutoWrapText(true)
				.Font(FCoreStyle::GetDefaultFontStyle("Regular", 9))
				.ColorAndOpacity(FSlateColor::UseSubduedForeground())
				.Text(FText::FromString(Stage->Detail))
			];
		}

		Box->AddSlot().AutoHeight().Padding(0.f, 3.f)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Top).Padding(0.f, 1.f, 8.f, 0.f)
			[
				SNew(SBox).WidthOverride(16.f).HeightOverride(16.f).HAlign(HAlign_Center).VAlign(VAlign_Center)
				[
					Icon
				]
			]
			+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)
			[
				Labels
			]
		];
	}
}

void SAssetMoverFindings::Construct(const FArguments& InArgs)
{
	ChildSlot
	[
		SAssignNew(Box, SVerticalBox)
	];
}

void SAssetMoverFindings::SetFindings(const TArray<AssetMover::Text::FFinding>& Findings)
{
	using namespace AssetMover;
	Box->ClearChildren();
	if (Findings.IsEmpty())
	{
		Box->AddSlot().AutoHeight()
		[
			SNew(STextBlock)
			.ColorAndOpacity(FSlateColor::UseSubduedForeground())
			.Text(FText::FromString(TEXT("Nothing needs your attention.")))
		];
		return;
	}

	for (const Text::FFinding& Finding : Findings)
	{
		TSharedRef<SVerticalBox> Content = SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight()
			[
				SNew(STextBlock)
				.AutoWrapText(true)
				.Font(FCoreStyle::GetDefaultFontStyle("Bold", 10))
				.Text(FText::FromString(Finding.Title))
			];
		if (!Finding.Detail.IsEmpty())
		{
			Content->AddSlot().AutoHeight().Padding(0.f, 2.f, 0.f, 0.f)
			[
				SNew(STextBlock)
				.AutoWrapText(true)
				.ColorAndOpacity(FSlateColor::UseSubduedForeground())
				.Text(FText::FromString(Finding.Detail))
			];
		}
		if (!Finding.Items.IsEmpty())
		{
			// Selectable text, so the list can be copied into a bug report or a search.
			Content->AddSlot().AutoHeight().Padding(0.f, 4.f, 0.f, 0.f)
			[
				SNew(SExpandableArea)
				.InitiallyCollapsed(true)
				.AreaTitle(FText::FromString(FString::Printf(TEXT("Show list (%d)"), Finding.Items.Num())))
				.AreaTitleFont(FCoreStyle::GetDefaultFontStyle("Regular", 9))
				.BorderImage(Widgets::GetRecessedBrush())
				.BodyContent()
				[
					SNew(SBox)
					.MaxDesiredHeight(180.f)
					[
						SNew(SMultiLineEditableTextBox)
						.IsReadOnly(true)
						.AutoWrapText(false)
						.Font(FCoreStyle::GetDefaultFontStyle("Mono", 9))
						.Text(FText::FromString(FString::Join(Finding.Items, TEXT("\n"))))
					]
				]
			];
		}

		Box->AddSlot().AutoHeight().Padding(0.f, 0.f, 0.f, 10.f)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Top).Padding(0.f, 1.f, 10.f, 0.f)
			[
				SNew(SImage).Image(Widgets::GetSeverityIcon(Finding.Severity))
			]
			+ SHorizontalBox::Slot().FillWidth(1.f)
			[
				Content
			]
		];
	}
}
