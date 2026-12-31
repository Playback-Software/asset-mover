#pragma once

#include "CoreMinimal.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "JsonObjectConverter.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Templates/Function.h"

struct FAssetMoverJob;
struct FAssetMoverReport;
struct FAssetMoverStage;
struct FAssetMoverBackupManifest;

/** Shared helpers for paths, redirects, files, job storage and actor-file ownership. */
namespace AssetMover
{
	/**
	 * Set and map key functions that compare strings exactly. FString's own == and GetTypeHash ignore case, so a TSet<FString> of
	 * file names would accept "foo.uasset" for a recorded "Foo.uasset" on a case-sensitive file system, where both can exist.
	 */
	struct FExactStringKeyFuncs : DefaultKeyFuncs<FString>
	{
		static bool Matches(const FString& A, const FString& B)
		{
			return A.Equals(B, ESearchCase::CaseSensitive);
		}
		static uint32 GetKeyHash(const FString& Key)
		{
			return FCrc::StrCrc32(*Key);
		}
	};
	using FExactStringSet = TSet<FString, FExactStringKeyFuncs>;

	/** The same for maps (FString's own hash and == ignore case, so a plain TMap<FString, ...> merges file names that differ only in case). */
	template <typename ValueType>
	struct TExactStringMapKeyFuncs : TDefaultMapKeyFuncs<FString, ValueType, false>
	{
		static bool Matches(const FString& A, const FString& B)
		{
			return A.Equals(B, ESearchCase::CaseSensitive);
		}
		static uint32 GetKeyHash(const FString& Key)
		{
			return FCrc::StrCrc32(*Key);
		}
	};
	template <typename ValueType>
	using TExactStringMap = TMap<FString, ValueType, FDefaultSetAllocator, TExactStringMapKeyFuncs<ValueType>>;

	// Content paths ----------------------------------------------------------

	/** Trims, uses forward slashes, adds a leading slash and drops trailing ones: " Game/Castle/ " -> "/Game/Castle". */
	FString NormalizeContentPath(const FString& InPath);

	/** Checks that a move from Source to Destination is allowed: both inside one content root that belongs to this project. */
	bool ValidateMove(const FString& Source, const FString& Destination, FString& OutError);

	/** "/Game/Castle/Level" -> "/Game/" and "Castle/Level". */
	bool SplitMount(const FString& ContentPath, FString& OutMount, FString& OutRelative);

	/** Folder holding the actor files of maps under ContentPath: "/Game/Castle" -> "/Game/__ExternalActors__/Castle". */
	FString GetExternalActorsPath(const FString& ContentPath);

	/** Same for external objects: "/Game/Castle" -> "/Game/__ExternalObjects__/Castle". */
	FString GetExternalObjectsPath(const FString& ContentPath);

	/** Absolute folder on disk for a content path. */
	bool ContentPathToDirectory(const FString& ContentPath, FString& OutDirectory);

	/** Resolves symlinks/reparse points from the deepest existing ancestor and normalizes separators (lowercased on Windows). */
	FString CanonicalProjectPath(FString Path);

	/** True when Directory (and every intermediate component below its mount folder, plus its canonical path) stays strictly inside ContentPath's mount folder without symlinks/reparse points. */
	bool IsDirectoryInsideMountContent(const FString& ContentPath, const FString& Directory, FString& OutError);

	/** True when PackageName is Root or inside it (folder boundary, case-insensitive). */
	bool IsUnderContentPath(const FString& PackageName, const FString& Root);

	/** Moves PackageName from OldRoot to NewRoot. Empty when it is not under OldRoot. */
	FString RemapPackageName(const FString& PackageName, const FString& OldRoot, const FString& NewRoot);

	// Asset classes ----------------------------------------------------------

	/** Niagara and Cascade assets, which are resaved in their own process. */
	bool IsVfxClass(const FString& ClassName);

	/** 0 for user-defined structs and enums (resaved first), 1 for everything else. */
	int32 GetResavePriority(const FString& ClassName);

	// Redirects --------------------------------------------------------------

	FString MakeRedirectLine(const FString& OldRoot, const FString& NewRoot);

	enum class ERedirectEdit : uint8
	{
		Added,
		AlreadyPresent,
		Conflict,
	};

	/**
	 * Adds the wildcard package redirect to ini text, inside [CoreRedirects]. Pure function so it can be tested.
	 * Conflicts: OldRoot already redirects elsewhere, NewRoot is inside a redirected folder, or an existing redirect points
	 * into OldRoot (Unreal follows one redirect, so moving a moved folder again would break the older references).
	 */
	ERedirectEdit AddRedirectToIniText(const FString& InText, const FString& OldRoot, const FString& NewRoot, FString& OutText, FString& OutError);

	/**
	 * The PackageRedirects values in [CoreRedirects] of ini text as Unreal's own parser stores them (multi-line values joined, quotes
	 * and // comments handled), after the file's own '+', '-' and clear lines. A '-' line removes the first entry whose stored value
	 * is exactly the same, letter case included (FConfigValue compares a CRC of the value).
	 */
	TArray<FString> ReadPackageRedirectValues(const FString& IniText);
	/** The values of the '-PackageRedirects' lines in [CoreRedirects] of ini text, as Unreal's parser stores them. */
	TArray<FString> ReadPackageRedirectRemovals(const FString& IniText);

	struct FRedirectPair
	{
		FString OldRoot;
		FString NewRoot;
	};

	/**
	 * The redirects a move needs: the folder, and its actor and object folders. Packages name an actor or object file's
	 * package directly when they import from it, so those package names need their own redirect.
	 */
	TArray<FRedirectPair> GetRedirectsForMove(const FString& Source, const FString& Destination);

	/**
	 * Applies AddRedirectToIniText for each pair to a file, keeping its encoding. With bWrite false it only checks.
	 * Writing copies the original to BackupPath, writes a temporary file, reads it back, then replaces the original.
	 * A file that exists but cannot be read is an error, never treated as empty.
	 */
	bool AddRedirectsToIniFile(const FString& IniPath, const TArray<FRedirectPair>& Redirects, bool bWrite, const FString& BackupPath, int32& OutAdded, FString& OutError);
	bool RemoveOwnedRedirects(const FString& IniPath, const FString& BeforePath, TConstArrayView<FRedirectPair> Redirects,
		bool bWrite, FString& OutError, bool* OutHasChanges = nullptr);

	// Load problems ----------------------------------------------------------

	/**
	 * True for log output that can mean a load lost data, so the package must not be saved: any error, and warnings from
	 * the categories that report missing imports, type mismatches and serialization failures.
	 */
	bool IsLoadProblem(ELogVerbosity::Type Verbosity, const FName& Category);

	/** The first MaxLines such lines in a finished child process log. A log that cannot be read counts as one problem. */
	TArray<FString> FindLoadProblemsInLog(const FString& LogFilePath, int32 MaxLines);

	// Child processes --------------------------------------------------------

	/** How a child process's log says it ended. */
	struct FChildLogEnd
	{
		/** "Commandlet <Name> finished execution (result N)" was logged; CommandletResult is the last such N. */
		bool bCommandletFinished = false;
		int32 CommandletResult = -1;
		/** "LogExit: Exiting." was logged after that line: the engine shut down normally. */
		bool bEngineExited = false;
		/** "Log file closed" was logged: the process wrote its last line. */
		bool bLogClosed = false;
	};

	/** Reads FChildLogEnd from log text. Pure function so it can be tested. */
	FChildLogEnd ParseChildLogEnd(const FString& LogText);

	/** ParseChildLogEnd on a log file, readable while its process still holds it open. */
	FChildLogEnd ReadChildLogEnd(const FString& LogFilePath);

	/** True when the last few KB of a log show "Log file closed". Cheap enough to poll while the process runs. */
	bool HasLogClosed(const FString& LogFilePath);

	enum class EProcessState : uint8
	{
		/** Ended, or no such process. */
		Gone,
		Running,
		/**
		 * The process has set its exit code, so it called ExitProcess (or was terminated) and runs none of its own code
		 * any more, but it has not ended. On some Windows machines Unreal processes stay like this for good, holding
		 * their memory, after a module or driver blocks the end of process teardown.
		 */
		Exiting,
	};

	/** State of a process this one started. OutExitCode is set for Gone and Exiting when the exit code is known. */
	EProcessState GetProcessState(FProcHandle& Process, int32* OutExitCode = nullptr);

	/** State of any process by id. A process this user cannot query counts as Running. */
	EProcessState GetProcessState(uint32 ProcessId, int32* OutExitCode = nullptr);

	// Files ------------------------------------------------------------------

	struct FDirStats
	{
		int32 Files = 0;
		int64 Bytes = 0;
	};

	FDirStats GetDirStats(const FString& Directory);

	/** True for OS-generated folder metadata files (.DS_Store, Thumbs.db, desktop.ini, AppleDouble ._*). */
	bool IsOsMetadataFilename(const FString& Filename);

	/** Builds a per-file size + MD5 manifest across Subdirs under BackupDir (ignoring OS metadata files). */
	bool BuildBackupManifest(const FString& BackupDir, const TArray<FString>& Subdirs, FAssetMoverBackupManifest& OutManifest, FString& OutError);

	/**
	 * Builds a per-file size + MD5 manifest of several folders (read only). Each entry's RelativePath starts with the folder's label,
	 * for example "Content/Meshes/Rock.uasset". A folder that does not exist contributes nothing. Links are never followed: a folder
	 * holding one makes this fail, like BuildBackupManifest.
	 */
	bool BuildFolderManifest(const TArray<TPair<FString, FString>>& LabelledFolders, FAssetMoverBackupManifest& OutManifest, FString& OutError);

	/** Verifies every file in Manifest still exists under BackupDir with its exact size and MD5 hash, and rejects unexpected non-metadata files or unrecorded restore folders. */
	bool VerifyBackupManifest(const FString& BackupDir, const FAssetMoverBackupManifest& Manifest, FString& OutError, const TArray<FString>* AllowedSubdirs = nullptr);

	/** Counts non-OS-metadata files under Directory recursively. */
	int32 CountNonMetadataFiles(const FString& Directory);
	bool DirectoryHasFiles(const FString& Directory);

	/** Renames a folder (instant on one volume); falls back to copy, compare and delete. Fails if To exists. */
	bool MoveDirectory(const FString& From, const FString& To, FString& OutError);

	/** Copies a folder tree and checks file count and size match. Fails if To exists. */
	bool CopyDirectory(const FString& From, const FString& To, FString& OutError);
	bool HaveIdenticalFiles(const FString& A, const FString& B);
	/** Counts and sizes the files under Directory, skipping OS metadata files such as .DS_Store. */
	FDirStats GetNonMetadataDirStats(const FString& Directory);
	/**
	 * The Detail text RunStage gives a stage it stopped before the body began. Only a stage with this exact Detail is known
	 * never to have started; a "stopped" stage from v0.1.0 may have been running when it was marked.
	 */
	extern const TCHAR* const StoppedBeforeStartDetail;
	/** True when the stage is known not to have started: pending, skipped, or stopped with StoppedBeforeStartDetail. */
	bool StageNeverStarted(const FAssetMoverStage& Stage);
	/**
	 * True when the job's ClearDestination stage may have deleted part or all of the old destination: its clear-started.txt marker
	 * exists, or the stage finished without the "nothing will be replaced" warning, or (a report without stage StartedUtc, from
	 * before that marker existed) the stage was left running, failed or stopped after it began. A stage that recorded StartedUtc but
	 * no marker refused before deleting anything and is false.
	 */
	bool HasClearedDestination(const FString& JobDir, const FAssetMoverReport& Report);
	/**
	 * True when the job folder holds anything a run writes (report.json, progress.json, report.md, inventory.json, a backup manifest,
	 * snapshots, rollback or parked folders, clear-started.txt, restore-in-progress.txt, DefaultEngine.ini.before): the job ran, even
	 * if its report is gone. A cancelled editor launch leaves only job.json, logs and launch handshake files.
	 */
	bool DidJobRun(const FString& JobDir);
	/**
	 * True when the job's Move stage may have moved files: it is done, or it started and either wrote move-started.txt or ran under a
	 * version that did not write that marker (bTracksMoveStart false), so nothing is known.
	 */
	bool MayHaveMoved(const FString& JobDir, const FAssetMoverReport& Report);
	/** False when ProcessId plainly runs another program than an Unreal editor (a recorded id reused after a restart); true if unknown. */
	bool IsProcessPossiblyUnrealEditor(uint32 ProcessId);
	/** True when Directory, after resolving links, is a content folder on disk (project, mounted root or discovered plugin), lies inside one, or holds one. */
	bool FindContentRootNesting(const FString& Directory, FString& OutContentRoot);
	/**
	 * When a job last changed project content (ISO-8601 UTC, ordered as text): over its Move stage (unless StageNeverStarted) and a
	 * ClearDestination that may have deleted files (HasClearedDestination), the latest of each stage's StartedUtc and FinishedUtc.
	 * The report's UpdatedUtc is refreshed by every save, so it is used only for a stage with neither time (a v0.1.0 report), and
	 * then only with bUnknownIsLatest (for another job; with false the report's StartedUtc, the earliest possible time, is used).
	 * A job whose stages never ran uses its StartedUtc.
	 */
	FString GetContentChangedUtc(const FString& JobDir, const FAssetMoverReport& Report, bool bUnknownIsLatest = true);
	/**
	 * True when job OtherJobId (report OtherReport, not rolled back) changed content (Move ran, or ClearDestination may have deleted
	 * files) at or after ThisJob last did, in folders overlapping ThisJob's source or destination, so rolling back ThisJob first
	 * would copy older files over that job's work. A report that names no folders counts when the job's clear-started.txt exists.
	 * Folders are compared by name, where they resolve now, and where each report recorded them (SourceDiskDir/DestinationDiskDir).
	 */
	bool IsLaterOverlappingJob(const FAssetMoverJob& ThisJob, const FAssetMoverReport& ThisReport, const FString& OtherJobId, const FAssetMoverReport& OtherReport);
	/**
	 * Empty when job JobId's report loads and names its source and destination; otherwise a refusal message saying the report is
	 * unreadable and naming its folder under Saved/AssetMover/Jobs, for a caller that found the job blocking (it has clear-started.txt,
	 * or its job.json names overlapping folders).
	 */
	FString DescribeUnreadableJobReport(const FString& JobId);
	/**
	 * True when two content paths are nested by name or resolve to nested folders on disk (for example two mounts of one folder).
	 * A path whose mount is not loaded is resolved through the discovered plugin of that name (enabled or not, via IPluginManager);
	 * when there is no such mount or plugin nothing on disk can be that folder, so only the name check applies.
	 * bAssumeOverlapIfUnresolvable is kept for source compatibility and only applies to text that is not a content path at all.
	 */
	bool ContentPathsOverlap(const FString& A, const FString& B, bool bAssumeOverlapIfUnresolvable = false);
	/**
	 * The id of a job whose rollback started but did not finish and whose folders (content, external actors, external objects) overlap
	 * Source or Destination, by name, where they resolve now, or where the reports recorded them (ThisReport, when given, supplies
	 * this job's recorded folders); empty if none.
	 */
	FString FindInterruptedRollbackOverlap(const FString& Source, const FString& Destination, const FString& ExcludeJobId, const FAssetMoverReport* ThisReport = nullptr);
	/** Lists every file under Directory; fails if the tree contains a symbolic link, reparse point, or unreadable entry. */
	bool ListFilesWithoutLinks(const FString& Directory, TArray<FString>& OutFiles, FString* OutError = nullptr);
	/** True when Path, or any folder between it and StopAt (inclusive), is a symlink or reparse point; also true when Path is not under StopAt. */
	bool HasLinkedPathComponent(const FString& Path, const FString& StopAt);
	/** True when every file currently in SubsetDir also exists in SupersetDir with identical content (and SupersetDir contains no links). */
	bool HaveIdenticalSubsetFiles(const FString& SubsetDir, const FString& SupersetDir);

	bool DeleteDirectory(const FString& Directory, FString& OutError);
	/** Deletes a directory tree without following symlinks or Windows reparse points. */
	bool DeleteDirectoryNoFollow(const FString& Directory, FString& OutError);
	bool HasPendingDirectoryMove(const FString& From, const FString& To);
	/** Removes cross-volume staging leftovers (.assetmover-copy, .assetmover-retired, .assetmover-publish) for From -> To. */
	bool CleanupDirectoryMoveArtifacts(const FString& From, const FString& To, FString& OutError);
	/** True when any destination folder (content, external actors, or external objects) exists on disk. */
	bool DoesDestinationExist(const FString& DestinationDir, const FString& DestinationActorsDir, const FString& DestinationObjectsDir);
	/** Verifies that Path (if it exists) is not read-only and its parent folder can be written to. */
	bool CanWriteFile(const FString& Path, FString& OutError);
	/**
	 * Path with every run of backslashes after the start collapsed to one; a leading "\\\\" (UNC) is kept. Win32 collapses them
	 * itself, but not in a path given the \\\\?\\ extended-length prefix, which then fails with ERROR_INVALID_NAME.
	 */
	FString CollapseDuplicateBackslashes(const FString& Path);
	bool ReplaceFileAtomically(const FString& To, const FString& From);
	bool WriteTextAtomically(const FString& Path, const FString& Text);

	/** Removes empty parent folders of Directory, stopping at StopAt (not removed). */
	void PruneEmptyParents(const FString& Directory, const FString& StopAt);

	/** Occurrences of Needle in Bytes, as 8-bit text or UTF-16LE. */
	int32 CountTextOccurrences(const TArray<uint8>& Bytes, const FString& Needle);

	class FTextSearch
	{
	public:
		explicit FTextSearch(const FString& Needle);
		int32 Count(const TArray<uint8>& Bytes) const;
		bool SearchFile(const FString& Filename, bool& bFound) const;

	private:
		TArray<uint8> Utf8;
		TArray<uint8> Utf16;
	};

	/**
	 * Checks for active Unreal processes that could write to this project.
	 * Always returns true if any Asset Mover child worker recorded by a job in this project is still running.
	 * On Linux, checks any UnrealEditor / commandlet process using this project (bIgnoreOtherEditors does not bypass it).
	 * On Windows, checks UnrealEditor-Cmd.exe always and UnrealEditor.exe unless bIgnoreOtherEditors is set, skipping either when
	 * its command line shows it runs another project (MayProcessTargetProject).
	 * On macOS, checks UnrealEditor processes (interactive and commandlets) unless bIgnoreOtherEditors is set.
	 * This process and IgnoreProcessId never count.
	 */
	bool IsAnyEditorRunning(TArray<uint32>* OutExitingEditors = nullptr, bool bIgnoreOtherEditors = false, uint32 IgnoreProcessId = 0, bool bCleanupStaleChildren = true);

	/**
	 * Decides, the way the engine picks its project at startup (ParseGameProjectFromCommandLine), whether an Unreal process may be
	 * running the project at ProjectPath (a CanonicalProjectPath). Args is the process's argv with Args[0] the executable;
	 * EnvCmdLineArgs is its UE-CmdLineArgs environment variable (empty when unset), which the engine appends to its command line.
	 * ResolveRelative turns a relative path into an absolute one as that process sees it and returns false when it cannot.
	 * True when the project the engine would open (the first project= value, else the first token when it does not start with a
	 * dash) is this one, by project file or by game name, or when no usable project is named at all, since the editor then opens
	 * whichever project it remembers (bOutNoProjectNamed is then set, so a caller can look for other evidence). A positional project file that project= overrides, or a later project=, does not count.
	 * A relative project file that cannot be resolved counts when its name is this project's.
	 */
	bool DoesProcessCommandLineTargetProject(const TArray<FString>& Args, const FString& EnvCmdLineArgs, const FString& ProjectPath,
		TFunctionRef<bool(const FString& RelativePath, FString& OutAbsolutePath)> ResolveRelative, bool* bOutNoProjectNamed = nullptr);

	/** The command line an Unreal process on Linux or macOS sees: argv[1..] joined the way CommonUnixMain does, then UE-CmdLineArgs. */
	FString BuildProcessCommandLine(const TArray<FString>& Args, const FString& EnvCmdLineArgs);

	/**
	 * For an editor whose command line names no project: true when the files it holds open show it runs another project, so it
	 * cannot be running the project at ProjectPath. That is when none of OpenFiles is inside this project's folder and one is a
	 * log in <Folder>/Saved/Logs where HasProjectFile(<Folder>) (the engine picks its project before it opens its log there).
	 * False whenever CmdLine moves the log or the saved folder (abslog=, saveddir=, userdir=), since the log then proves nothing.
	 */
	bool DoOpenFilesShowAnotherProject(const TArray<FString>& OpenFiles, const FString& ProjectPath, const FString& CmdLine,
		TFunctionRef<bool(const FString& Folder)> HasProjectFile);

	/** Records an active child worker PID on disk so a resumed run never overwrites files while a surviving child writes. */
	bool RecordActiveChild(const FString& JobDir, uint32 ProcessId, const FString& ExecutableName, const FString& Label);
	void ClearActiveChild(const FString& JobDir, uint32 ProcessId);
	/** True when any job in this project has a recorded child worker process that is still running. */
	bool HasAnyRunningJobChild(FString* OutActiveChildInfo = nullptr, bool bCleanupStale = true);

	/**
	 * True when an UnrealEditor-Cmd.exe commandlet that may run this project is running on Windows (false on other platforms): one
	 * whose command line and UE-CmdLineArgs name this project, name none, or cannot be read.
	 */
	bool IsAnyCommandletProcessRunning();

#if PLATFORM_WINDOWS
	/**
	 * Reads another process's executable path, its argv as CommandLineToArgvW splits its command line (as the engine does), and its
	 * UE-CmdLineArgs environment variable (empty when unset). False when the process cannot be opened or read.
	 */
	bool ReadProcessLaunchInfo(uint32 ProcessId, FString& OutImagePath, TArray<FString>& OutArgs, FString& OutEnvCmdLineArgs);
	/** False only when the process's command line shows it runs a project other than ProjectPath (a CanonicalProjectPath). */
	bool MayProcessTargetProject(uint32 ProcessId, const FString& ProjectPath);
#endif

	/** Checks live FCoreRedirects (including plugin and other ini files) for forward and reverse-chain conflicts. */
	bool CheckLiveRedirectsConflict(const TArray<FRedirectPair>& Redirects, FString& OutError);

	/** Checks live FCoreRedirects (forward, reverse, and destination) for every package being moved. */
	bool CheckLiveRedirectsForPackages(const TArray<FString>& SourcePackages, const FString& SourceRoot, const FString& DestinationRoot, FString& OutError);

	/**
	 * True when CommandLine (this process's, which includes the UE-CmdLineArgs it started with) or EnvCmdLineArgs (the UE-CmdLineArgs
	 * environment variable now, which a relaunched editor inherits) holds -DefEngineIni=<path>, the engine switch that loads <path>
	 * in place of the project's Config/DefaultEngine.ini. A value naming DefaultEngineIniPath itself (compared as written, links not resolved) does not count.
	 * OutSwitch names the switch, its value and where it was found. Other config switches (-ini:Engine:..., -EngineIni= for the saved
	 * Engine.ini, -CustomConfig=) do not replace DefaultEngine.ini, so they are not reported.
	 */
	bool FindDefaultEngineIniOverride(const FString& CommandLine, const FString& EnvCmdLineArgs, const FString& DefaultEngineIniPath, FString& OutSwitch);

	/**
	 * Checks Engine config layers loaded after DefaultEngine.ini (and project platform/user Engine inis) for PackageRedirects clears
	 * or removals that would erase this move's redirects, and refuses when -DefEngineIni= (FindDefaultEngineIniOverride) replaces
	 * DefaultEngine.ini.
	 */
	bool CheckEngineConfigLayersForRedirectClears(const TArray<FRedirectPair>& Redirects, FString& OutError);
	/**
	 * As above; bIncludeProcessCommandLine re-parses this process's own -ini:Engine switches. The one-argument form does that only in
	 * a commandlet: the editor's own command line reaches no process that depends on the redirects.
	 */
	bool CheckEngineConfigLayersForRedirectClears(const TArray<FRedirectPair>& Redirects, FString& OutError, bool bIncludeProcessCommandLine);

	/** True when BackupDir lies under this project's configured backup root. */
	bool IsPathUnderCurrentBackupRoot(const FString& BackupDir);

	/** True when Path lies inside this project's default Saved/AssetMover/Backups folder. */
	bool IsPathUnderCurrentProjectDir(const FString& Path);

	/** True when Report's backup belongs to the currently open project and is safe to delete from Cleanup. */
	/**
	 * True when BackupDir has no asset-mover-backup.txt owner marker (a v0.1.0 backup) or its marker names JobId and this project.
	 * False with a reason when the marker is unreadable or names another job or project: the folder then holds that job's files.
	 */
	bool CheckBackupOwnerMarker(const FString& BackupDir, const FString& JobId, FString& OutReason);
	bool IsBackupOwnedByCurrentProject(const FAssetMoverReport& Report, FString& OutReason);

	/** The interactive editor executable next to this one: UnrealEditor.exe, UnrealEditor, or the binary inside UnrealEditor.app. */
	FString GetEditorExecutable();

	/** The executable for headless runs: UnrealEditor-Cmd where the platform has one, otherwise the editor itself. */
	FString GetCommandletExecutable();

	/**
	 * Starts a headless run: the commandlet executable with this project, -run=AssetMover and RunArguments (for example
	 * -Job="..." or -Resume=<JobId>). With bGui the run shows its progress window and, on Windows, starts without a
	 * console window; without it, Windows shows the console. The run breaks away from this process, so closing the
	 * editor does not end it. LogName is the log file under the job's logs folder.
	 */
	bool LaunchRun(const FString& JobId, const FString& RunArguments, bool bGui, const FString& LogName, uint32& OutProcessId, FProcHandle& OutProcess, FString& OutError);

	// Jobs -------------------------------------------------------------------

	FString UtcNow();
	FString MakeJobId();
	FString GetJobsDirectory();
	FString GetJobDirectory(const FString& JobId);
	FString GetQuarantineRoot();
	FString GetProjectFileFull();
	FString GetDefaultEngineIniPath();
	FString GetProjectLockName();
	bool IsValidJobId(const FString& JobId);

	template <typename T>
	bool SaveJson(const T& Value, const FString& Path)
	{
		FString Text;
		if (!FJsonObjectConverter::UStructToJsonObjectString(Value, Text))
		{
			return false;
		}
		return WriteTextAtomically(Path, Text);
	}

	template <typename T>
	bool LoadJson(T& OutValue, const FString& Path)
	{
		// SaveJson writes a unique temp file and atomically replaces Path, so Path itself is always complete.
		FString Text;
		if (!FFileHelper::LoadFileToString(Text, *Path))
		{
			return false;
		}
		return FJsonObjectConverter::JsonObjectStringToUStruct(Text, &OutValue);
	}

	// Actor and object files (one file per actor) --------------------------------

	struct FOrphanGroup
	{
		/** Absolute folder whose files belong to no existing map. */
		FString Directory;
		int32 Files = 0;
		int64 Bytes = 0;
	};

	/** Actor and object folders under /Game whose owning map no longer exists. Loaded packages count as owners when asked. */
	TArray<FOrphanGroup> FindOrphanedExternalFiles(bool bConsiderLoadedPackages);

	/** Existing, non-empty actor and object folders for one map package. */
	TArray<FString> GetExternalDirectoriesForMap(const FString& MapPackageName);

	/** True when any loaded package lives at ContentPath or below it. */
	bool IsAnyPackageLoadedUnder(const FString& ContentPath);

	/** Moves folders to Saved/AssetMover/Quarantine/<stamp>/ with a manifest, so nothing is deleted outright. */
	bool QuarantineDirectories(const TArray<FString>& Directories, const FString& Reason, FString& OutQuarantineDir, FString& OutError);

	/** One folder set aside in a quarantine, as its manifest records it. */
	struct FQuarantinedFolder
	{
		/** Where it is now, inside the quarantine. */
		FString QuarantinedDir;
		/** Where it came from. */
		FString OriginalDir;
		int32 Files = 0;
		int64 Bytes = 0;
	};

	struct FQuarantineEntry
	{
		/** Absolute folder Saved/AssetMover/Quarantine/<stamp>. */
		FString Directory;
		FString Reason;
		FString CreatedUtc;
		TArray<FQuarantinedFolder> Folders;
	};

	/** Every quarantine, newest first, read from their manifests. */
	TArray<FQuarantineEntry> ListQuarantines();

	/**
	 * Moves a quarantine's folders back to where they came from. A folder whose original path exists again is left where
	 * it is and reported. The quarantine folder is removed once nothing is left in it.
	 */
	bool RestoreQuarantine(const FQuarantineEntry& Entry, int32& OutRestored, FString& OutError);

	/** True while another process is working on the job (its progress.json says running and that process is alive). */
	bool IsJobRunning(const FString& JobId);

	/** Job ids under Saved/AssetMover/Jobs, newest first. */
	TArray<FString> ListJobIds();
}
