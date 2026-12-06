# ShaderLibrary

An Unreal Engine plugin providing shared HLSL shader utilities, selective lit Toon rendering, physically based water and underwater effects, skybox shaders, interactive foliage, and a runtime weather system.

- **Version**: `1.0.0`
- **Category**: `Rendering`
- **Author**: `BxKangKi`
- **Module Type**: `Runtime` (`LoadingPhase: PostConfigInit`)
- **Shader Virtual Path**: `/Plugin/ShaderLibrary` → `Shaders/`
- **License**: MIT License (Copyright © 2026 BxKangKi)

## Key Features

- **Runtime Weather System (`UWeatherRuntimeSubsystem`, `AWeatherRuntimeActor`)**
  - Built on `UGameInstanceSubsystem` to automatically spawn, track, and clean up the active weather actor across world transitions (`OnWorldCleanup`).
  - A 256 × 256 top-down orthographic capture stores linear depth in centimetres in one 16-bit floating-point channel (R16F). Each texel records the uppermost visible blocker in a 96 m × 96 m area. Rain, snow, surface wetness and water ripples compare each receiver’s height against that blocker, so the top of a bridge stays exposed and the ground below stays sheltered when the camera moves above the deck. A nonblocking GPU readback supplies the native precipitation batch. The actor also supports authored Niagara rain systems.
  - Supports `Rain` and snow presets (`Snow`, `Blizzard`, `Sleet`) with smooth time-based `SurfaceCoverage` transitions driven by configurable wetness rise/dry and snow accumulation/melt rates.
- **Selective Lit Toon Rendering (`Toon.ush`, `Content/Toon/`)**
  - Resolves primary Sun/Moon atmospheric directional lighting to compute Toon base color, shadow emissive, and outline masks.
  - Includes Material Functions for raytracing, mobile HDR, subsurface, shadow, and translucent switches, along with the `SP_ToonSSS` subsurface profile.
- **Water Surface & Underwater Rendering (`WaterSurface.ush`, `Underwater.ush`, `Content/Water/`)**
  - Provides multi-octave organic water surface normals (`WaterSurfaceNormalQuality`) designed for both Raster and Hardware Ray Tracing.
  - Implements Beer-Lambert optical attenuation and scattering (Jerlov Type IB/II coefficients), underwater light shafts, haze/blur, and chromatic aberration post-processing (`MPP_UnderWater`, `MPP_Water_ChromaticAbberation`).
- **Interactive Foliage & Skybox (`Foliage.ush`, `Skybox.ush`)**
  - Computes stem-hinged foliage bending for up to four dynamic interactors (`FoliageInteractor0`–`3`) combined with ambient wind sway.
  - Includes Sun/Moon disk masks, exposure-compensated moon radiance (`MoonRadiance`), and celestial UV helpers.
- **Post-Process, Decal & Procedural Material Library**
  - Ships with `PP_Outline` (plus 8 specialized outline instances), `PP_Color_Shadows`, `PP_StepLighting`, `PP_Weather`, caustics decals (`M_Caustics`), procedural patterns (Checkerboard, Perlin Noise, Stripes, Voronoi), glass, and vertex-color materials.
- **Shader source mapping** (`FShaderLibraryModule`)
  - Registers the shipped `.ush` files under `/Plugin/ShaderLibrary` at startup.

## Requirements & Dependencies

### Plugin Dependencies (`ShaderLibrary.uplugin`)
- `Niagara` (Enabled)

### Module Dependencies (`ShaderLibrary.Build.cs`)
- **Public**: `Core`, `CoreUObject`, `Engine`
- **Private**: `Niagara`, `Projects`, `RenderCore`, `RHI`

## Installation & Setup

1. Copy the `ShaderLibrary` folder into your Unreal project's `Plugins/` directory.
2. Ensure the `Niagara` plugin is enabled in your project.
3. Enable **Shader Library** in your `.uproject` file or via **Edit → Plugins** in the Unreal Editor.
4. To control the weather subsystem or actor from C++, add `"ShaderLibrary"` to your module's `*.Build.cs`.

## Directory Structure

```text
ShaderLibrary/
├── ShaderLibrary.uplugin
├── Shaders/
│   ├── ShaderLibrary.ush              # Common math, coordinate, normal, and caustics utilities
│   ├── Toon.ush                       # Sun/Moon selective lit Toon shading & outline mask
│   ├── WaterSurface.ush               # Multi-octave organic water surface normals
│   ├── Underwater.ush                 # Beer-Lambert underwater attenuation, light shafts & haze
│   ├── Skybox.ush                     # Celestial disk masks & exposure-compensated moon radiance
│   ├── Foliage.ush                    # 4-interactor stem-hinged foliage bending & wind sway
│   ├── PostProcess.ush                # HDR-preserving weather post-process (RS_WeatherPostProcess)
│   └── Niagara.ush                    # Orthographic capture WorldToUV & DepthCheck helpers
├── Content/
│   ├── MPC_ShaderLibrary.uasset       # Shared Material Parameter Collection
│   ├── Toon/                          # MF_Toon, switch functions, M_Blur, SP_ToonSSS
│   ├── Water/                         # M_Water, underwater post-process, 17 Material Functions, textures
│   ├── PostProcess/                   # PP_Outline (8 instances), PP_Weather, PP_StepLighting, etc.
│   ├── Niagara/                       # BP_Rain, NG_Rain, NET_Rain, DepthCollision scripts
│   ├── Skybox/                        # M_Skybox, SM_Skybox, MF_Moon, MF_Stars
│   ├── Foliage/                       # M_Foliage
│   ├── Decals/                        # M_Decal, M_Caustics, caustics textures
│   ├── Procedural/                    # Checkerboard, Perlin Noise, Stripes, Voronoi
│   └── Misc/                          # M_Glass, M_Vertex_Color & 13 utility Material Functions
└── Source/ShaderLibrary/
    ├── ShaderLibrary.Build.cs
    ├── Public/
    │   ├── ShaderLibraryModule.h
    │   └── Weather/
    │       ├── WeatherRuntimeSubsystem.h
    │       └── WeatherRuntimeActor.h
    └── Private/
        ├── ShaderLibraryModule.cpp
        └── Weather/
            ├── WeatherRuntimeSubsystem.cpp
            └── WeatherRuntimeActor.cpp
```

## Usage

### 1. Runtime Weather Control (C++ / Blueprint)
Access `UWeatherRuntimeSubsystem` directly from your `UGameInstance`:

```cpp
#include "Weather/WeatherRuntimeSubsystem.h"

if (UGameInstance* GI = GetGameInstance())
{
    if (UWeatherRuntimeSubsystem* Weather = GI->GetSubsystem<UWeatherRuntimeSubsystem>())
    {
        Weather->SetWeatherCamera(PlayerCameraComponent);
        Weather->ApplyWeather(TEXT("Rain"), 0.8f, true); // Also supports "Snow", "Blizzard", "Sleet"
    }
}
```

Call `Weather->ClearWeather()` to stop new precipitation. The actor retires once the remaining surface water and snow have cleared.

With PIE stopped, run `Automation RunTests ShaderLibrary.Weather.RoofCaptureRHI` in the Unreal Editor console on Metal or DirectX. The test creates a bridge deck and adjacent ground, verifies the R16F target, and checks the deck top, the sheltered ground and exposed ground from three camera positions below and above the deck. It requires an active rendering backend.

#### Key `AWeatherRuntimeActor` Properties
| Property | Default | Description |
| :--- | :--- | :--- |
| `CaptureHeightOffset` | `1500 cm` | Height of the precipitation source above the observer |
| `PrecipitationRadiusMeters` | `160 m` | Maximum horizontal radius of the native particle field |
| `WetnessRiseRate` / `WetnessDryRate` | `0.18` / `0.07` | Surface wetting and drying rates |
| `SnowAccumulationRate` / `SnowMeltRate` | `0.025` / `0.015` | Snow accumulation and melting rates |

### 2. Including HLSL Shaders (`/Plugin/ShaderLibrary/*.ush`)
On module startup, `Shaders/` is automatically mapped to `/Plugin/ShaderLibrary`:

```hlsl
#include "/Plugin/ShaderLibrary/ShaderLibrary.ush"
#include "/Plugin/ShaderLibrary/Toon.ush"
```

| Shader File | Main Entry Functions |
| :--- | :--- |
| `ShaderLibrary.ush` | `InvLerp`, `NormalToTangent`, `ParticlePosToScreenUV`, `WorldToTangent`, `NormalFromBase`, `CausticsFadeOut` |
| `Toon.ush` | `ToonResolveNormal`, `ToonResolveLights`, `ToonComputeOutlineMask`, `ToonComputeShading` |
| `WaterSurface.ush` | `SampleWaterSlope`, `WaterSurfaceNormalQuality` |
| `Underwater.ush` | `UnderWaterShaftMatrixWithParams`, `UnderWaterHazeWithParams` |
| `Skybox.ush` | `SkyDiskMask`, `CelestialCoverage`, `MoonRadiance`, `ComposeMoon`, `MoonUV`, `StarUV` |
| `Foliage.ush` | `FoliageInteractiveBend`, `FoliageInteractiveBendCompact` |
| `PostProcess.ush` | `RS_WeatherPostProcess` |
| `Niagara.ush` | `WorldToUV`, `DepthCheck` |

## License

MIT License — Copyright © 2026 BxKangKi