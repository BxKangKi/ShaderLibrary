using System.IO;
using UnrealBuildTool;

public class ShaderLibrary : ModuleRules
{
    public ShaderLibrary(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        bUseUnity = true;
        PrivateIncludePaths.Add(Path.Combine(PluginDirectory, "Shaders"));

        PublicDependencyModuleNames.AddRange(
            new string[]
            {
                "Core",
                "CoreUObject",
                "Engine"
            });

        PrivateDependencyModuleNames.AddRange(
            new string[]
            {
                "Niagara",
                "ProceduralMeshComponent",
                "Projects",
                "RenderCore",
                "RHI"
            });
    }
}
