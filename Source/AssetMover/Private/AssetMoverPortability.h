#pragma once

#include "CoreMinimal.h"
#include "AssetMoverTypes.h"

/**
 * Checks of the file names a move will create, against the naming rules of the platforms the project is built or shared on.
 * Everything here works on the strings the file system reported, before an FName folds their case, so two files that differ
 * only in case are still two files. Nothing is renamed; findings only say what would not survive a copy to the other platform.
 */
namespace AssetMover::Portability
{
	/** Which rules apply. Native resolves to the platform running the job (Windows rules on Windows, Linux rules elsewhere). */
	struct FRules
	{
		bool bWindows = false;
		bool bLinux = false;
	};

	FRules ResolveRules(EAssetMoverPortabilityTarget Target);
	/** "native", "win64", "linux" or "both". */
	FString ToString(EAssetMoverPortabilityTarget Target);
	bool TryParseTarget(const FString& Text, EAssetMoverPortabilityTarget& OutTarget);

	struct FBudget
	{
		/** Longest full path, in characters, before a generated or destination path is reported. */
		int32 MaxPathLength = 240;
		/** A path over the budget blocks instead of warning. */
		bool bStrict = false;
	};

	struct FFinding
	{
		/** The offending path or folder, as the file system spelled it. */
		FString Path;
		FString Message;
		/** Definitely fails on a target platform, so the move should not start. */
		bool bBlocking = false;
	};

	struct FResult
	{
		TArray<FFinding> Findings;

		bool HasBlocking() const;
		/** One line per finding, "path: message". */
		TArray<FString> Describe(bool bBlockingOnly) const;
	};

	/** CON, PRN, AUX, NUL, COM1-9 and LPT1-9, with or without an extension, in any case. */
	bool IsWindowsReservedName(const FString& Segment);
	/** True with the character when the name holds one Windows file names cannot (< > : " | ? * or a control character). */
	bool FindWindowsInvalidChar(const FString& Segment, TCHAR& OutChar);
	/** A name ending in a space or a period, which Windows silently strips. "." and ".." are not names. */
	bool HasTrailingSpaceOrPeriod(const FString& Segment);

	/** Checks each folder and file name of a forward-slash path (relative, or the part of a content path after its mount). */
	void CheckPathSegments(const FString& Path, const FRules& Rules, FResult& InOut);

	/**
	 * Files or folders in the same folder whose names differ only in case, which collide on a case-insensitive target
	 * (Windows). Reports each colliding group once, at its shallowest folder. A no-op unless Rules.bWindows.
	 */
	void FindCaseCollisions(const FString& Label, const TArray<FString>& RelativePaths, const FRules& Rules, FResult& InOut);

	/** A path longer than the budget (characters, so UTF-16 units on the platforms that count them). */
	bool IsOverBudget(const FString& FullPath, const FBudget& Budget);

	/** One group of files that move together (content, actor files or object files). */
	struct FPathGroup
	{
		/** For messages, for example "content". */
		FString Label;
		/** Absolute destination folder, forward slashes. */
		FString DestinationRoot;
		/** Name of this group's folder inside the backup: Source, ExternalActors or ExternalObjects. */
		FString BackupSubdir;
		/** Files under the source folder, relative to it, with forward slashes, exactly as the file system spelled them. */
		TArray<FString> RelativePaths;
	};

	struct FInputs
	{
		TArray<FPathGroup> Groups;
		/** The destination content path, for example /Game/ThirdParty/Pack. */
		FString DestinationContentPath;
		/** The job's backup folder (BackupDir/JobId). Empty when no backup is taken. */
		FString BackupRoot;
		/** The job folder, which holds snapshots and the parked files of a rollback. */
		FString JobDir;
		/** Replace jobs back up and park the old destination too. */
		bool bReplace = false;
	};

	/** Maps a map's relative path (no extension) to its snapshot folder name, the way the pipeline does ('/' becomes '~'). */
	FString GetSnapshotFolderName(const FString& MapRelativePathWithoutExtension);

	/**
	 * Every check: names (reserved, invalid, trailing), case collisions, and the lengths of the destination files and of the
	 * backup, snapshot, staging and rollback paths the move will generate from them.
	 */
	FResult Analyze(const FInputs& Inputs, EAssetMoverPortabilityTarget Target, const FBudget& Budget);
}
