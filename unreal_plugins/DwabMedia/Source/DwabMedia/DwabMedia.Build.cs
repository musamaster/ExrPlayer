using UnrealBuildTool;

public class DwabMedia : ModuleRules
{
	public DwabMedia(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"MediaAssets"
			});

		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"CoreUObject",
				"Engine",
				"Media",
				"MediaUtils",
				"Projects",
				"RenderCore",
				"RHI"
			});

		if (Target.Platform == UnrealTargetPlatform.Win64)
		{
			PublicDefinitions.Add("DWABMEDIA_PLATFORM_CUDA=1");
			AddEngineThirdPartyPrivateStaticDependencies(Target, "DX12");
			PrivateDependencyModuleNames.Add("D3D11RHI");
			PrivateDependencyModuleNames.Add("D3D12RHI");
			RuntimeDependencies.Add("$(PluginDir)/Binaries/Win64/dwab_d3d12_streamer.exe");
		}
	}
}
