using System.IO;
using UnrealBuildTool;

public class AssetMover : ModuleRules
{
	public AssetMover(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		// UE 5.8 exposes the package reader's symbols, but keeps its header under Internal.
		PrivateIncludePaths.Add(Path.Combine(EngineDirectory, "Source", "Runtime", "AssetRegistry", "Internal"));

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine",
			"DeveloperSettings",
		});

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"ApplicationCore",
			"AssetRegistry",
			"ContentBrowser",
			"InputCore",
			"Json",
			"JsonUtilities",
			"MainFrame",
			// IPluginManager, to keep backups out of the Content folders of plugins that are not enabled.
			"Projects",
			"Settings",
			// ISourceControlModule, to read (never change) the state of the files a move touches.
			"SourceControl",
			"Slate",
			"SlateCore",
			// Draws the progress window in the -run=AssetMover process, where the engine's renderer is off.
			"StandaloneRenderer",
			"ToolMenus",
			"UnrealEd",
		});

		if (Target.Platform == UnrealTargetPlatform.Win64)
		{
			// CommandLineToArgvW, to read another editor's command line the way the engine splits its own.
			PublicSystemLibraries.Add("shell32.lib");
		}
	}
}
