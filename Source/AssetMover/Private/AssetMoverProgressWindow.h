#pragma once

#include "CoreMinimal.h"
#include "AssetMoverPipeline.h"
#include "AssetMoverTypes.h"

/**
 * The window that shows a run while the editor is closed. It lives in the -run=AssetMover process, drawn by Slate's
 * standalone renderer, and is only created with -Gui. The run never waits on it: drawing happens while the run waits
 * on worker processes, and heavy file work runs on a background thread (see FAssetMoverPipeline::RunBlocking).
 */
class FAssetMoverProgressWindow : public IAssetMoverRunObserver
{
public:
	/**
	 * Starts standalone Slate and opens the window. Returns null with OutError set when this machine cannot show a
	 * window (no display, no graphics driver); the run then carries on headless or stops, as the caller decides.
	 * Writes <JobDir>/window-ready when the window is on screen, so the editor knows it can close.
	 */
	static TSharedPtr<FAssetMoverProgressWindow> Create(const FString& JobId, const FString& Operation, const FAssetMoverJob& Job, FString& OutError);

	virtual ~FAssetMoverProgressWindow() override;

	// IAssetMoverRunObserver
	virtual void Tick() override;
	virtual void OnProgress(const FAssetMoverProgress& InProgress) override;
	virtual void OnReport(const FAssetMoverReport& InReport) override;
	virtual bool IsStopRequested() const override { return bStopRequested; }
	virtual EAssetMoverFollowUp OnFinished(const FAssetMoverReport& InReport) override;

	/** Closes the window and shuts standalone Slate down. Safe to call more than once. */
	void Close();

private:
	struct FPrivate;
	FAssetMoverProgressWindow();
	TUniquePtr<FPrivate> Private;
	bool bStopRequested = false;
};
