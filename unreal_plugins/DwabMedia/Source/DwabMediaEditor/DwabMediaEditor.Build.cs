using UnrealBuildTool;

public class DwabMediaEditor : ModuleRules
{
	public DwabMediaEditor(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"CoreUObject",
				"DwabMedia",
				"Engine",
				"UnrealEd"
			});

		PrivateIncludePathModuleNames.AddRange(
			new string[]
			{
				"AssetTools"
			});
	}
}
