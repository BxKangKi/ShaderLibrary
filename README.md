# ShaderLibrary

An Unreal Engine 5 plugin providing shared HLSL shader utilities, selective lit Toon rendering, physically based water and underwater effects, skybox shaders, interactive foliage, wireframe/Niagara helpers, and a depth-occluded runtime weather system.

- **Version**: `1.0.0`
- **Category**: `Rendering`
- **Author**: `BxKangKi`
- **Module Type**: `Runtime` (`LoadingPhase: PostConfigInit`)
- **Shader Virtual Path**: `/Plugin/ShaderLibrary` → `Shaders/`
- **License**: MIT License (Copyright © 2026 BxKangKi)

## Key Features

- **Runtime Weather System (`UWeatherRuntimeSubsystem`, `AWeatherRuntimeActor`, `UWeatherPrecipitationComponent`, `UWeatherSurfaceComponent`, `WeatherCapturePolicy`)**
  - Built on `UGameInstanceSubsystem` to automatically spawn, track, and retire the active weather actor across world transitions (`OnWorldCleanup`).
  - Uses a 256 × 256 top-down orthographic capture storing linear depth in centimeters in a single 16-bit floating-point channel (`R16F`) across a 96 m × 96 m footprint. Rain, snow, surface wetness, and water ripples compare receiver height against the captured blocker so roofs and bridge decks shelter areas below while remaining exposed on top.
  - Drives both a native procedural-mesh precipitation field (`UWeatherPrecipitationComponent`, fed by nonblocking GPU readback) and authored Niagara rain systems, alongside time-based `SurfaceCoverage` transitions (`Rain`, `Snow`, `Blizzard`, `Sleet`) for wetness rise/dry and snow accumulation/melt.
  - Includes RHI automation tests (`ShaderLibrary.Weather.RoofCaptureRHI` and precipitation field tests).
- **Selective Lit Toon Rendering (`Toon.ush`, `Content/Toon/`)**
  - Resolves primary Sun/Moon atmospheric directional lighting to compute Toon base color, shadow emissive, and outline masks.
  - Includes Material Functions for raytracing, mobile HDR, subsurface, shadow, and translucent switches, plus the `SP_ToonSSS` subsurface profile.
- **Water Surface & Underwater Rendering (`WaterSurface.ush`, `Underwater.ush`, `RainRipples.ush`, `Content/Water/`)**
  - Provides multi-octave organic water surface normals (`WaterSurfaceNormalQuality`) for Raster and Hardware Ray Tracing, plus weather-driven rain ripple normal perturbation (`RainRipples.ush`).
  - Implements Beer-Lambert optical attenuation and scattering (Jerlov Type IB/II coefficients), underwater light shafts, haze/blur, and chromatic aberration post-processing (`MPP_UnderWater`, `MPP_Water_ChromaticAbberation`).
- **Interactive Foliage & Skybox (`Foliage.ush`, `Skybox.ush`)**
  - Computes stem-hinged foliage bending for up to four dynamic interactors (`FoliageInteractor0`–`3`) combined with ambient wind sway.
  - Provides Sun/Moon disk masks, exposure-compensated moon radiance (`MoonRadiance`), and celestial UV helpers.
- **Post-Process, Decal, Wireframe & Procedural Material Library**
  - Ships with `PP_Outline` (plus 8 specialized outline instances), `PP_Color_Shadows`, `PP_StepLighting`, `PP_Weather`, caustics decals (`M_Caustics`), wireframe overlay shaders (`Wireframe.ush`), Niagara particle helpers (`Niagara.ush`), procedural patterns (Checkerboard, Perlin Noise, Stripes, Voronoi), glass, and vertex-color materials.

## Requirements & Dependencies

### Plugin Dependencies (`ShaderLibrary.uplugin`)
- `Niagara` (Enabled)

### Module Dependencies (`ShaderLibrary.Build.cs`)
- **Public**: `Core`, `CoreUObject`, `Engine`
- **Private**: `Niagara`, `ProceduralMeshComponent`, `Projects`, `RenderCore`, `RHI`

## Directory Structure

```text
ShaderLibrary/
├── ShaderLibrary.uplugin
├── Shaders/
│   ├── ShaderLibrary.ush              # Common math, coordinate, normal, and caustics utilities
│   ├── Toon.ush                       # Sun/Moon selective lit Toon shading & outline mask
│   ├── WaterSurface.ush               # Multi-octave organic water surface normals
│   ├── Underwater.ush                 # Beer-Lambert underwater attenuation, light shafts & haze
│   ├── RainRipples.ush                # Procedural raindrop ripple normals for wet/water surfaces
│   ├── Skybox.ush                     # Celestial disk masks & exposure-compensated moon radiance
│   ├── Foliage.ush                    # 4-interactor stem-hinged foliage bending & wind sway
│   ├── PostProcess.ush                # HDR-preserving weather post-process (RS_WeatherPostProcess)
│   ├── WeatherCaptureConstants.ush    # Shared orthographic roof-capture constants
│   ├── WeatherDepth.ush               # Orthographic depth sampling & shelter occlusion helpers
│   ├── WeatherSurface.ush             # Surface wetness, puddle, and snow accumulation shading
│   ├── Niagara.ush                    # Shared Niagara HLSL particle helpers
│   └── Wireframe.ush                  # Anti-aliased wireframe overlay utilities
├── Content/
│   ├── MPC_ShaderLibrary.uasset       # Shared Material Parameter Collection
│   ├── Toon/                          # MF_Toon, switch functions, M_Blur, SP_ToonSSS
│   ├── Water/                         # M_Water, underwater post-process, Material Functions, textures
│   ├── PostProcess/                   # PP_Outline (8 instances), PP_Weather, PP_StepLighting, etc.
│   ├── Skybox/                        # M_Skybox, SM_Skybox, MF_Moon, MF_Stars
│   ├── Foliage/                       # M_Foliage
│   ├── Decals/                        # M_Decal, M_Caustics, caustics textures
│   ├── Procedural/                    # Checkerboard, Perlin Noise, Stripes, Voronoi
│   └── Misc/                          # M_Glass, M_Vertex_Color & utility Material Functions
└── Source/ShaderLibrary/
    ├── ShaderLibrary.Build.cs
    ├── Public/
    │   ├── ShaderLibraryModule.h
    │   └── Weather/
    │       ├── WeatherCapturePolicy.h
    │       ├── WeatherRuntimeActor.h
    │       ├── WeatherRuntimeSubsystem.h
    │       └── WeatherSurfaceComponent.h
    └── Private/
        ├── ShaderLibraryModule.cpp
        └── Weather/
            ├── PrecipitationField.h
            ├── WeatherPrecipitationComponent.h/.cpp
            ├── WeatherRuntimeActor.cpp
            ├── WeatherRuntimeSubsystem.cpp
            ├── WeatherSurfaceComponent.cpp
            ├── WeatherPrecipitationTests.cpp
            └── WeatherRoofCaptureTests.cpp
```

## Usage

### 1. Runtime Weather Control (C++ / Blueprint)

```cpp
#include "Weather/WeatherRuntimeSubsystem.h"

if (UGameInstance* GI = GetGameInstance())
{
    if (UWeatherRuntimeSubsystem* Weather = GI->GetSubsystem<UWeatherRuntimeSubsystem>())
    {
        Weather->SetWeatherCamera(PlayerCameraComponent);
        Weather->ApplyWeather(TEXT("Rain"), 0.8f, true); // Supports "Rain", "Snow", "Blizzard", "Sleet"
    }
}
```

Call `Weather->ClearWeather()` to stop new precipitation; the actor retires automatically once remaining surface wetness and snow have cleared.

With PIE stopped, run `Automation RunTests ShaderLibrary.Weather.RoofCaptureRHI` in the Unreal Editor console on Metal or DirectX to verify the `R16F` roof-occlusion capture across deck, sheltered, and exposed positions.

#### Key `AWeatherRuntimeActor` Properties
| Property | Default | Description |
| :--- | :--- | :--- |
| `CaptureHeightOffset` | `1500 cm` | Height of the precipitation capture plane above the observer |
| `PrecipitationRadiusMeters` | `160 m` | Maximum horizontal radius of the native precipitation field |
| `WetnessRiseRate` / `WetnessDryRate` | `0.18` / `0.07` | Surface wetting and drying rates |
| `SnowAccumulationRate` / `SnowMeltRate` | `0.025` / `0.015` | Snow accumulation and melting rates |

### 2. Including HLSL Shaders (`/Plugin/ShaderLibrary/*.ush`)
On module startup, `Shaders/` is automatically mapped to `/Plugin/ShaderLibrary`:

```hlsl
#include "/Plugin/ShaderLibrary/ShaderLibrary.ush"
#include "/Plugin/ShaderLibrary/Toon.ush"
```

| Shader File | Main Responsibilities / Entry Points |
| :--- | :--- |
| `ShaderLibrary.ush` | `InvLerp`, `NormalToTangent`, `ParticlePosToScreenUV`, `WorldToTangent`, `NormalFromBase`, `CausticsFadeOut` |
| `Toon.ush` | `ToonResolveNormal`, `ToonResolveLights`, `ToonComputeOutlineMask`, `ToonComputeShading` |
| `WaterSurface.ush` | `SampleWaterSlope`, `WaterSurfaceNormalQuality` |
| `Underwater.ush` | `UnderWaterShaftMatrixWithParams`, `UnderWaterHazeWithParams` |
| `RainRipples.ush` | Procedural raindrop ripple normal synthesis for wet surfaces |
| `Skybox.ush` | `SkyDiskMask`, `CelestialCoverage`, `MoonRadiance`, `ComposeMoon`, `MoonUV`, `StarUV` |
| `Foliage.ush` | `FoliageInteractiveBendWithDirection`, `FoliageInteractiveBendCompact` |
| `PostProcess.ush` | `RS_WeatherPostProcess` |
| `WeatherCaptureConstants.ush` / `WeatherDepth.ush` / `WeatherSurface.ush` | Orthographic roof-capture shelter testing, surface wetness, and snow accumulation shading |
| `Niagara.ush` / `Wireframe.ush` | Niagara particle helpers and wireframe overlay utilities |

## License

MIT License — Copyright © 2026 BxKangKi.
