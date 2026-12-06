// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#include "Weather/WeatherSurfaceComponent.h"
#include "Weather/WeatherCapturePolicy.h"
#include "WeatherCaptureConstants.ush"
#include "Components/DecalComponent.h"
#include "Components/PrimitiveComponent.h"
#include "Components/HierarchicalInstancedStaticMeshComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/EngineTypes.h"
#include "Engine/StaticMesh.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/Volume.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderTargetPool.h"
#include "UObject/StrongObjectPtr.h"
#include "HAL/PlatformTime.h"
#include "Misc/StringBuilder.h"
#include "Materials/Material.h"
#include "MaterialShared.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialParameterCollectionInstance.h"
#include "NiagaraComponent.h"
#include "NiagaraEmitter.h"
#include "NiagaraEmitterHandle.h"
#include "NiagaraSpriteRendererProperties.h"
#include "NiagaraSystem.h"
#include "ProceduralMeshComponent.h"
#include "RHIGPUReadback.h"
#include "RenderingThread.h"
#include "TextureResource.h"
#include <atomic>

namespace WeatherSurfaceRealtime
{
    // The downward view stores the distance to the highest opaque surface in each column.
    // Snapping Z in large bands keeps the mask stable as the player crosses above or below a deck.
    constexpr int32 DepthRes = SL_ROOF_RESOLUTION;
    constexpr int32 CoarseDepthRes = SL_ROOF_COARSE_RESOLUTION;
    constexpr float OrthoWidthCm = SL_ROOF_WIDTH_CM;
    constexpr float CoarseMaxWidthCm = SL_ROOF_COARSE_MAX_WIDTH_CM;
    constexpr double CaptureXYSnapCm = SL_ROOF_XY_SNAP_CM;
    constexpr double CaptureZSnapCm = SL_ROOF_Z_SNAP_CM;
    constexpr double CaptureDepthCm = SL_ROOF_DEPTH_CM;
    constexpr double CaptureOffsetZCm = SL_ROOF_TOP_OFFSET_CM;
    constexpr float UniformCeilingBiasCm = SL_ROOF_BIAS_CM;
    constexpr double PeriodCm = 262144.0;

    static float ComputeCoarseOrthoWidthCm(const float RenderRadiusCm)
    {
        return FMath::Clamp(RenderRadiusCm * 2.0f, OrthoWidthCm * 2.0f, CoarseMaxWidthCm);
    }

    static double ComputeCoarseXYSnapCm(const float CoarseWidthCm)
    {
        const double Steps = FMath::Max(1.0, FMath::FloorToDouble((static_cast<double>(CoarseWidthCm) / 32.0) / CaptureXYSnapCm));
        return Steps * CaptureXYSnapCm;
    }

    template <int32 N>
    static bool NameContainsAny(const FName InName, const TCHAR* const (&Keywords)[N])
    {
        TStringBuilder<256> Buf;
        InName.AppendString(Buf);
        const TCHAR* Str = Buf.ToString();
        for (const TCHAR* Keyword : Keywords)
        {
            if (FCString::Stristr(Str, Keyword) != nullptr)
            {
                return true;
            }
        }
        return false;
    }

    static bool NameContains(const FName InName, const TCHAR* Keyword)
    {
        TStringBuilder<256> Buf;
        InName.AppendString(Buf);
        return FCString::Stristr(Buf.ToString(), Keyword) != nullptr;
    }
    static_assert(sizeof(FFloat16) == 2, "R16F readback requires two bytes per pixel");
    static_assert(CaptureDepthCm <= 65504.0, "R16F capture depth must remain finite");

    const FName RoofName(TEXT("WeatherRoofDepth"));
    const FName StocksName(TEXT("WeatherStoredSurface"));
    const FName IgnoreTag(TEXT("WeatherIgnoreRoof"));
    const FName StaticRoofTag(TEXT("WeatherStaticRoof"));

    using EWeatherKind = WeatherCapturePolicy::EWeather;

    // Exact analytic gimbal-lock-free world-down quaternion (Pitch=-90 deg: Forward=-Z, Right=+Y, Up=+X).
    static FQuat GetWorldDownQuat()
    {
        static const FQuat DownQuat(0.0, UE_INV_SQRT_2, 0.0, UE_INV_SQRT_2);
        return DownQuat;
    }

    static FLinearColor ToLinearVec(const FVector& V)
    {
        return FLinearColor(static_cast<float>(V.X), static_cast<float>(V.Y), static_cast<float>(V.Z), 0.f);
    }

    static bool ShouldHideActorFromRoofCapture(const AActor* Actor)
    {
        if (!IsValid(Actor)) return false;
        if (Actor->IsHidden() || Actor->ActorHasTag(IgnoreTag) || Actor->IsA<AVolume>() || Actor->IsA<APawn>())
        {
            return true;
        }
        // Check physics simulation before string inspection to skip dynamic props cheaply.
        if (const USceneComponent* Root = Actor->GetRootComponent();
            IsValid(Root) && Root->Mobility == EComponentMobility::Movable)
        {
            if (const UPrimitiveComponent* Prim = Cast<UPrimitiveComponent>(Root);
                IsValid(Prim) && Prim->IsSimulatingPhysics())
            {
                return true;
            }
        }

        static constexpr const TCHAR* ClassOnlyKeywords[] = {
            TEXT("VehiclePawn"), TEXT("InstancedEntityRender")
        };
        static constexpr const TCHAR* HiddenKeywords[] = {
            TEXT("Skybox"), TEXT("SkySphere"), TEXT("SkyAtmosphere"), TEXT("SkyLight"),
            TEXT("WorldEnv"), TEXT("EnvManager"), TEXT("VolumetricCloud"), TEXT("WeatherRuntime"),
            TEXT("BP_Weather"), TEXT("ExponentialHeightFog"), TEXT("WaterActor"), TEXT("Impostor")
        };

        if (const UClass* ActorClass = Actor->GetClass())
        {
            const FName ClassFName = ActorClass->GetFName();
            if (NameContainsAny(ClassFName, ClassOnlyKeywords) || NameContainsAny(ClassFName, HiddenKeywords))
            {
                return true;
            }
            if (NameContains(ClassFName, TEXT("DynamicActor")))
            {
                if (const UPrimitiveComponent* Prim = Cast<UPrimitiveComponent>(Actor->GetRootComponent());
                    IsValid(Prim) && Prim->IsSimulatingPhysics())
                {
                    return true;
                }
            }
        }
        return NameContainsAny(Actor->GetFName(), HiddenKeywords);
    }

    static bool IsImpostorMaterialInterface(const UMaterialInterface* Mat)
    {
        if (!IsValid(Mat)) return false;
        if (NameContains(Mat->GetFName(), TEXT("Impostor"))) return true;
        const UMaterial* Base = Mat->GetMaterial();
        return Base != Mat && IsValid(Base) && NameContains(Base->GetFName(), TEXT("Impostor"));
    }

    // Returns true ONLY for standalone impostor primitives, never for multi-LOD real buildings
    // that merely carry an impostor material in their farthest LOD slot (LOD 0 is forced in capture).
    static bool IsImpostorPrimitive(const UPrimitiveComponent* Prim)
    {
        if (!IsValid(Prim)) return false;
        if (NameContains(Prim->GetFName(), TEXT("Impostor"))) return true;
        if (const UStaticMeshComponent* SMC = Cast<UStaticMeshComponent>(Prim))
        {
            if (const UStaticMesh* Mesh = SMC->GetStaticMesh(); IsValid(Mesh)
                && NameContains(Mesh->GetFName(), TEXT("Impostor")))
            {
                return true;
            }
        }
        const int32 NumMats = Prim->GetNumMaterials();
        bool bHasAnyValidMaterial = false;
        for (int32 Slot = 0; Slot < NumMats; ++Slot)
        {
            if (const UMaterialInterface* Mat = Prim->GetMaterial(Slot); IsValid(Mat))
            {
                bHasAnyValidMaterial = true;
                if (!IsImpostorMaterialInterface(Mat))
                {
                    return false;
                }
            }
        }
        return bHasAnyValidMaterial;
    }

    static bool IsTranslucentMaterialBlendMode(const EBlendMode Mode)
    {
        return Mode == BLEND_Translucent
            || Mode == BLEND_Additive
            || Mode == BLEND_Modulate
            || Mode == BLEND_AlphaComposite
            || Mode == BLEND_AlphaHoldout
            || Mode == BLEND_TranslucentColoredTransmittance;
    }

    static bool IsMaterialTranslucent(const UMaterialInterface* Mat)
    {
        if (!IsValid(Mat)) return false;
        if (IsTranslucentMaterialBlendMode(Mat->GetBlendMode())) return true;
        const UMaterial* Base = Mat->GetMaterial();
        return IsValid(Base) && IsTranslucentMaterialBlendMode(Base->GetBlendMode());
    }

    static bool IsFoliageMaterialInterface(const UMaterialInterface* Mat)
    {
        if (!IsValid(Mat)) return false;
        static constexpr const TCHAR* FoliageKeywords[] = {
            TEXT("Foliage"), TEXT("Grass"), TEXT("Leaf"), TEXT("Leaves"),
            TEXT("Bush"), TEXT("Fern"), TEXT("Plant"), TEXT("Vine"),
            TEXT("Weed"), TEXT("Flower"), TEXT("Shrub"), TEXT("Canopy")
        };
        if (NameContainsAny(Mat->GetFName(), FoliageKeywords)) return true;
        const UMaterial* Base = Mat->GetMaterial();
        return Base != Mat && IsValid(Base) && NameContainsAny(Base->GetFName(), FoliageKeywords);
    }

    static bool IsExplicitMaskedMaterialInterface(const UMaterialInterface* Mat)
    {
        if (!IsValid(Mat)) return false;
        // MI_Opaque / MI_OpaqueTwoSided may transiently use BLEND_Masked in some assets;
        // treat those as solid opaque architecture rather than alpha-cutout foliage/props.
        if (NameContains(Mat->GetFName(), TEXT("MI_Opaque"))) return false;
        if (Mat->GetBlendMode() == BLEND_Masked) return true;
        const UMaterial* Base = Mat->GetMaterial();
        return Base != Mat && IsValid(Base)
            && !NameContains(Base->GetFName(), TEXT("MI_Opaque"))
            && Base->GetBlendMode() == BLEND_Masked;
    }

    // Returns the single-mesh horizontal footprint (cm) for static/instanced meshes.
    // For ISM/HISM, uses the single-instance StaticMesh bounds rather than the aggregate cluster bounds
    // so a forest of small trees or grass clumps is evaluated by individual mesh size.
    static FVector2D GetSingleMeshHorizontalSizeCm(const UPrimitiveComponent* Prim)
    {
        if (const UStaticMeshComponent* SMC = Cast<UStaticMeshComponent>(Prim))
        {
            if (const UStaticMesh* Mesh = SMC->GetStaticMesh(); IsValid(Mesh))
            {
                const FVector LocalExtent = Mesh->GetBounds().BoxExtent;
                const FVector CompScale = SMC->GetComponentScale().GetAbs();
                const double SizeX = LocalExtent.X * 2.0 * FMath::Max(CompScale.X, 1.0e-3);
                const double SizeY = LocalExtent.Y * 2.0 * FMath::Max(CompScale.Y, 1.0e-3);
                return FVector2D(SizeX, SizeY);
            }
        }
        return FVector2D(Prim->Bounds.BoxExtent.X * 2.0, Prim->Bounds.BoxExtent.Y * 2.0);
    }

    // Excludes standalone impostors, foliage/vegetation, and small/complex masked-material meshes
    // (such as trees, bushes, and grass) from the orthographic roof depth capture so thin/cutout
    // geometry never produces shifting, angle-dependent ceiling patterns on the ground.
    static bool ShouldHidePrimitiveFromRoofCapture(const UPrimitiveComponent* Prim)
    {
        if (!IsValid(Prim)) return false;
        if (IsImpostorPrimitive(Prim)) return true;

        const UStaticMeshComponent* SMC = Cast<UStaticMeshComponent>(Prim);
        const UStaticMesh* Mesh = IsValid(SMC) ? SMC->GetStaticMesh() : nullptr;
        const int32 NumMats = IsValid(Mesh)
            ? FMath::Max(Prim->GetNumMaterials(), Mesh->GetStaticMaterials().Num())
            : Prim->GetNumMaterials();

        bool bHasAnyValidMaterial = false;
        bool bHasMasked = false;
        bool bHasNonMaskedSolid = false;

        for (int32 Slot = 0; Slot < NumMats; ++Slot)
        {
            const UMaterialInterface* Mat = Prim->GetMaterial(Slot);
            if (!IsValid(Mat) && IsValid(Mesh) && Mesh->GetStaticMaterials().IsValidIndex(Slot))
            {
                Mat = Mesh->GetStaticMaterials()[Slot].MaterialInterface;
            }
            if (!IsValid(Mat) || IsImpostorMaterialInterface(Mat)) continue;

            bHasAnyValidMaterial = true;
            if (IsFoliageMaterialInterface(Mat))
            {
                return true;
            }
            if (IsExplicitMaskedMaterialInterface(Mat))
            {
                bHasMasked = true;
            }
            else
            {
                bHasNonMaskedSolid = true;
            }
        }

        if (!bHasAnyValidMaterial || !bHasMasked)
        {
            return false;
        }

        // Masked meshes marked non-occluder (e.g. V3DMeshRendering foliage) or running WPO wind sway
        // should never act as solid weather ceilings.
        if (!Prim->bUseAsOccluder || (IsValid(SMC) && SMC->bEvaluateWorldPositionOffset))
        {
            return true;
        }

        // Purely masked small/medium meshes (trees, grass tufts, shrubs, fences, cutout props)
        // are excluded from roof capture while large opaque buildings/roofs remain unaffected.
        if (!bHasNonMaskedSolid)
        {
            const FVector2D FootprintCm = GetSingleMeshHorizontalSizeCm(Prim);
            if (FootprintCm.GetMax() <= static_cast<double>(SL_ROOF_MASKED_MAX_SIZE_CM))
            {
                return true;
            }
        }

        return false;
    }

    static bool HasImpostorMaterialSlot(const UStaticMeshComponent* SMC, const UStaticMesh* Mesh)
    {
        if (IsValid(SMC))
        {
            const int32 NumMats = SMC->GetNumMaterials();
            for (int32 Slot = 0; Slot < NumMats; ++Slot)
            {
                if (IsImpostorMaterialInterface(SMC->GetMaterial(Slot))) return true;
            }
        }
        if (IsValid(Mesh))
        {
            for (const FStaticMaterial& StaticMat : Mesh->GetStaticMaterials())
            {
                if (IsImpostorMaterialInterface(StaticMat.MaterialInterface)) return true;
            }
        }
        return false;
    }

    struct FRoofCaptureProxyNeeds
    {
        bool bNeedsForcedLod0 = false;
        bool bHasTranslucentSlot = false;
        bool bNeedsNoDistanceCull = false;
        bool bNeedsTwoSidedOpaque = false;

        bool RequiresProxy() const
        {
            return bNeedsForcedLod0 || bHasTranslucentSlot || bNeedsNoDistanceCull || bNeedsTwoSidedOpaque;
        }
    };

    // Identifies static/instanced meshes that can be dropped from the downward orthographic depth
    // capture (HISM/multi-LOD impostor collapse in ortho views, translucent glass roofs, distance
    // culling from the 307 m capture origin, or thin single-sided downward-facing ceiling planes).
    static FRoofCaptureProxyNeeds InspectRoofCaptureNeeds(const UStaticMeshComponent* SMC)
    {
        FRoofCaptureProxyNeeds Needs;
        if (!IsValid(SMC) || !SMC->IsRegistered() || !SMC->IsVisible() || SMC->bHiddenInGame
            || SMC->bVisibleInSceneCaptureOnly || ShouldHidePrimitiveFromRoofCapture(SMC))
        {
            return Needs;
        }
        const UStaticMesh* Mesh = SMC->GetStaticMesh();
        if (!IsValid(Mesh)) return Needs;
        if (SMC->Bounds.BoxExtent.X * 2.0 < static_cast<double>(SL_ROOF_MIN_SIZE_CM)
            || SMC->Bounds.BoxExtent.Y * 2.0 < static_cast<double>(SL_ROOF_MIN_SIZE_CM))
        {
            return Needs;
        }

        const int32 NumLODs = Mesh->GetNumLODs();
        if (NumLODs > 1 && SMC->ForcedLodModel != 1)
        {
            if (SMC->IsA<UHierarchicalInstancedStaticMeshComponent>() || HasImpostorMaterialSlot(SMC, Mesh))
            {
                Needs.bNeedsForcedLod0 = true;
            }
        }

        const bool bMeshDistCulled = (SMC->LDMaxDrawDistance > 0.f && SMC->LDMaxDrawDistance < static_cast<float>(CaptureDepthCm))
            || (SMC->CachedMaxDrawDistance > 0.f && SMC->CachedMaxDrawDistance < static_cast<float>(CaptureDepthCm));
        bool bInstanceDistCulled = false;
        if (const UInstancedStaticMeshComponent* ISMC = Cast<UInstancedStaticMeshComponent>(SMC))
        {
            bInstanceDistCulled = ISMC->InstanceEndCullDistance > 0
                && ISMC->InstanceEndCullDistance < static_cast<int32>(CaptureDepthCm);
        }
        Needs.bNeedsNoDistanceCull = bMeshDistCulled || bInstanceDistCulled;

        const int32 NumMats = FMath::Max(SMC->GetNumMaterials(), Mesh->GetStaticMaterials().Num());
        bool bHasOneSidedOpaque = false;
        for (int32 Slot = 0; Slot < NumMats; ++Slot)
        {
            const UMaterialInterface* Mat = SMC->GetMaterial(Slot);
            if (!IsValid(Mat) && Mesh->GetStaticMaterials().IsValidIndex(Slot))
            {
                Mat = Mesh->GetStaticMaterials()[Slot].MaterialInterface;
            }
            if (!IsValid(Mat)) continue;
            if (IsMaterialTranslucent(Mat))
            {
                Needs.bHasTranslucentSlot = true;
            }
            else
            {
                if (Mat->GetBlendMode() == BLEND_Opaque && !Mat->IsTwoSided())
                {
                    bHasOneSidedOpaque = true;
                }
            }
        }
        if (bHasOneSidedOpaque && SMC->Bounds.BoxExtent.Z < 25.0)
        {
            Needs.bNeedsTwoSidedOpaque = true;
        }
        return Needs;
    }
    static void ConfigureDepthSceneCapture(USceneCaptureComponent2D* Cap, UTextureRenderTarget2D* Target,
        const float WidthCm, const bool bForceLod0)
    {
        Cap->SetVisibility(true);
        Cap->SetHiddenInGame(false);
        Cap->Activate(true);
        Cap->bCaptureEveryFrame = false;
        Cap->bCaptureOnMovement = false;
        Cap->bAlwaysPersistRenderingState = false;
        Cap->ProjectionType = ECameraProjectionMode::Orthographic;
        Cap->OrthoWidth = WidthCm;
        Cap->bAutoCalculateOrthoPlanes = false;
        Cap->bUpdateOrthoPlanes = false;
        Cap->CustomNearClippingPlane = -1.0f;
        Cap->bUseCustomProjectionMatrix = true;
        Cap->CustomProjectionMatrix = FReversedZOrthoMatrix(
            WidthCm * 0.5, WidthCm * 0.5, 1.0 / CaptureDepthCm, 0.0);
        Cap->CaptureSource = SCS_SceneDepth;
        // Submit an independent capture before scheduling its readback, even when the main view skips rendering.
        Cap->bRenderInMainRenderer = false;
        Cap->bMainViewCamera = false;
        Cap->bMainViewResolution = false;
        Cap->DetailMode = DM_Low;
        if (bForceLod0)
        {
            // Force LOD 0 so multi-LOD meshes never substitute their far-distance impostor LOD as a ceiling.
            Cap->LODDistanceFactor = 0.001f;
            Cap->ShowFlags.SetLOD(false);
        }
        else
        {
            Cap->LODDistanceFactor = 1.0f;
            Cap->ShowFlags.SetLOD(true);
        }
        Cap->MaxViewDistanceOverride = 0.0f;
        Cap->PrimitiveRenderMode = ESceneCapturePrimitiveRenderMode::PRM_RenderScenePrimitives;
        Cap->TextureTarget = Target;
        Cap->ShowFlags.SetStaticMeshes(true);
        Cap->ShowFlags.SetInstancedStaticMeshes(true);
        Cap->ShowFlags.SetNaniteMeshes(true);
        Cap->ShowFlags.SetLandscape(true);
        Cap->ShowFlags.SetSkeletalMeshes(false);
        Cap->ShowFlags.SetBSP(true);
        Cap->ShowFlags.SetPostProcessing(false);
        Cap->ShowFlags.SetLighting(false);
        Cap->ShowFlags.SetDynamicShadows(false);
        Cap->ShowFlags.SetLumenGlobalIllumination(false);
        Cap->ShowFlags.SetLumenReflections(false);
        Cap->ShowFlags.SetSkyLighting(false);
        Cap->ShowFlags.SetFog(false);
        Cap->ShowFlags.SetAtmosphere(false);
        Cap->ShowFlags.SetVolumetricFog(false);
        Cap->ShowFlags.SetCloud(false);
        Cap->ShowFlags.SetTranslucency(false);
        Cap->ShowFlags.SetAntiAliasing(false);
        Cap->ShowFlags.SetMotionBlur(false);
        Cap->ShowFlags.SetDecals(false);
        Cap->ShowFlags.SetParticles(false);
        Cap->ShowFlags.SetBloom(false);
        Cap->ShowFlags.SetEyeAdaptation(false);
        Cap->ShowFlags.SetTemporalAA(false);
        Cap->MarkRenderStateDirty();
    }
}

using namespace WeatherSurfaceRealtime;

// The render thread owns the staging buffer from submission until it publishes Ready.
enum class ERoofCopyPhase : uint8 { Idle, Submitted, PollQueued, Ready, Failed };

struct FWeatherRoofReadback
{
    explicit FWeatherRoofReadback(const TCHAR* InName, int32 InResolution)
        : GPU(InName), Resolution(InResolution)
    {
    }
    FRHIGPUTextureReadback GPU;
    int32 Resolution = DepthRes;
    std::atomic<ERoofCopyPhase> Phase{ERoofCopyPhase::Idle};
    TArray<FFloat16> Staging;
    FVector AbsoluteOrigin = FVector::ZeroVector;
    float OrthoWidthCm = WeatherSurfaceRealtime::OrthoWidthCm;
};

struct FWeatherSurfaceState
{
    double ElapsedTime = 0.0;
    WeatherCapturePolicy::FSoil Open{0.f, 0.f, 1.f};
    WeatherCapturePolicy::FRates Rates{0.18f, 0.07f, 0.025f, 0.015f};
    EWeatherKind WeatherKind = EWeatherKind::Clear;
    float Intensity = 0.f;
    float SmoothedRippleRain = 0.f;

    FVector LastCaptureOrigin = FVector::ZeroVector;
    bool bHasCaptured = false;
    int32 CaptureWarmupFrames = 0;
    TWeakObjectPtr<UTextureRenderTarget2D> LastPublishedParticleRT;
    TWeakObjectPtr<UNiagaraSystem> LastPublishedParticleSystem;
    FLinearColor LastPublishedCaptureOrigin = FLinearColor(0.f, 0.f, 0.f, -1.f);
    FLinearColor LastPublishedCaptureParams = FLinearColor(0.f, 0.f, 0.f, -1.f);
    FLinearColor LastPublishedSurfaceParams = FLinearColor(-1.f, -1.f, -1.f, -1.f);
    float LastPublishedIsSnow = -1.f;
    bool bHasPublishedMPC = false;
    bool bHasPublishedCaptureMPC = false;
    bool bHasPublishedSurfaceMID = false;
    FLinearColor LastSurfaceWorldOrigin = FLinearColor(0.f, 0.f, 0.f, -1.f);
    FLinearColor LastSurfaceObserver = FLinearColor(0.f, 0.f, 0.f, -1.f);
    FLinearColor LastSurfaceWeatherStocks = FLinearColor(-1.f, -1.f, -1.f, -1.f);
    FLinearColor LastSurfacePatternOffset = FLinearColor(-1.f, -1.f, -1.f, -1.f);
    FLinearColor LastSurfaceGrid = FLinearColor(0.f, 0.f, 0.f, -1.f);
    FLinearColor LastSurfaceHistoryGrid = FLinearColor(-1.f, -1.f, -1.f, -1.f);
    FLinearColor LastSurfaceCombinedGrid = FLinearColor(-1.f, -1.f, -1.f, -1.f);
    FVector LastCoarseCaptureOrigin = FVector::ZeroVector;
    float LastCoarseOrthoWidthCm = 0.f;
    bool bHasCoarseCaptured = false;
    bool bOccluderMeshDirty = false;
    double NextSceneScanTime = -1.0;
    double NextPeriodicRecaptureTime = -1.0;
    double NextCoarseRecaptureTime = -1.0;
    double LastNearCaptureTime = -1.0;
    bool bWaterEnabled = false;
    double WaterHeightWorldZ = -1.e9;
    FVector LastWorldShift = FVector::ZeroVector;

    TArray<FWeatherWaterBox> WaterBoxes;
    TArray<TWeakObjectPtr<AActor>> CachedHiddenActors;
    TArray<TWeakObjectPtr<UPrimitiveComponent>> CachedHiddenImpostorComponents;
    TArray<TWeakObjectPtr<UStaticMeshComponent>> CachedProxyCandidateComponents;
    TArray<TWeakObjectPtr<AActor>> ActorsToInspect;
    TArray<TWeakObjectPtr<AActor>> NextHiddenActors;
    TArray<TWeakObjectPtr<UPrimitiveComponent>> NextHiddenImpostors;
    TArray<TWeakObjectPtr<UStaticMeshComponent>> NextProxyCandidates;
    int32 NextActorIndex = 0;
    uint64 LastProxySignature = 0;
    bool bProxySignatureValid = false;

    TSharedPtr<FWeatherRoofReadback, ESPMode::ThreadSafe> Readback;
    bool bNeedsReadbackAfterCapture = false;
    FVector PendingReadbackOrigin = FVector::ZeroVector;

    TSharedPtr<FWeatherRoofReadback, ESPMode::ThreadSafe> CoarseReadback;
    bool bNeedsCoarseReadbackAfterCapture = false;
    FVector PendingCoarseReadbackOrigin = FVector::ZeroVector;
    float PendingCoarseReadbackWidthCm = 0.f;

    TArray<FFloat16> CpuRoofDepth;
    FVector CpuCaptureOrigin = FVector::ZeroVector;
    int32 CpuDepthWidth = 0;
    int32 CpuDepthHeight = 0;

    TArray<FFloat16> CpuCoarseRoofDepth;
    FVector CpuCoarseCaptureOrigin = FVector::ZeroVector;
    int32 CpuCoarseDepthWidth = 0;
    int32 CpuCoarseDepthHeight = 0;
    float CpuCoarseOrthoWidthCm = 0.f;

    ~FWeatherSurfaceState() { ReleaseReadback(); }

    void ReleaseReadback()
    {
        if (Readback)
        {
            // FIFO after the last submitted copy/poll. Detached jobs cannot publish into a new session.
            ENQUEUE_RENDER_COMMAND(ReleaseWeatherRoofReadback)(
                [Old = MoveTemp(Readback)](FRHICommandListImmediate&) mutable { Old.Reset(); });
        }
        if (CoarseReadback)
        {
            ENQUEUE_RENDER_COMMAND(ReleaseWeatherCoarseRoofReadback)(
                [Old = MoveTemp(CoarseReadback)](FRHICommandListImmediate&) mutable { Old.Reset(); });
        }
        bNeedsReadbackAfterCapture = false;
        bNeedsCoarseReadbackAfterCapture = false;
        CpuRoofDepth.Empty();
        CpuDepthWidth = CpuDepthHeight = 0;
        CpuCoarseRoofDepth.Empty();
        CpuCoarseDepthWidth = CpuCoarseDepthHeight = 0;
        CpuCoarseOrthoWidthCm = 0.f;
        LastPublishedParticleRT.Reset();
        LastPublishedParticleSystem.Reset();
        SmoothedRippleRain = 0.f;
        bHasPublishedMPC = false;
    }
};

UWeatherSurfaceComponent::UWeatherSurfaceComponent()
{
    PrimaryComponentTick.bCanEverTick = false;
}

namespace
{
void WriteWeatherSurfaceMPC(
    UMaterialParameterCollectionInstance* MPCInst,
    const FLinearColor& SurfaceParams,
    const float IsSnow,
    const bool bForceClearRipples)
{
    if (!IsValid(MPCInst)) return;

    static const FName SurfaceParamsName(TEXT("WeatherSurfaceParams"));
    static const FName FeatureFlagsName(TEXT("WeatherFeatureFlags"));

    MPCInst->SetVectorParameterValue(SurfaceParamsName, SurfaceParams);

    (void)bForceClearRipples;
    FLinearColor FlagsVec(1.f, 0.f, 0.f, 0.f);
    const bool bHasFlagsVec = MPCInst->GetVectorParameterValue(FeatureFlagsName, FlagsVec);
    if (!bHasFlagsVec || !FMath::IsNearlyEqual(FlagsVec.B, IsSnow, 1.e-4f))
    {
        FlagsVec.B = IsSnow;
        MPCInst->SetVectorParameterValue(FeatureFlagsName, FlagsVec);
    }
}

void ClearRainRippleMPC(UMaterialParameterCollectionInstance* MPCInst)
{
    if (!IsValid(MPCInst)) return;

    static const FName SurfaceParamsName(TEXT("WeatherSurfaceParams"));
    static const FName FeatureFlagsName(TEXT("WeatherFeatureFlags"));

    FLinearColor SurfaceVec(0.f, 0.f, 0.f, 0.f);
    if (MPCInst->GetVectorParameterValue(SurfaceParamsName, SurfaceVec) && !FMath::IsNearlyZero(SurfaceVec.A, 1.e-4f))
    {
        SurfaceVec.A = 0.f;
        MPCInst->SetVectorParameterValue(SurfaceParamsName, SurfaceVec);
    }
    FLinearColor FlagsVec(1.f, 0.f, 0.f, 0.f);
    if (MPCInst->GetVectorParameterValue(FeatureFlagsName, FlagsVec) && !FMath::IsNearlyZero(FlagsVec.G, 1.e-4f))
    {
        FlagsVec.G = 0.f;
        MPCInst->SetVectorParameterValue(FeatureFlagsName, FlagsVec);
    }
}
} // namespace

void UWeatherSurfaceComponent::SetShaderLibraryMPC(UMaterialParameterCollection* InMPC)
{
    ShaderLibraryMPC = InMPC;
}

void UWeatherSurfaceComponent::SetOccluderMaterials(UMaterialInterface* InOpaque, UMaterialInterface* InTwoSided)
{
    if (IsValid(InOpaque)) OpaqueOccluderMaterial = InOpaque;
    if (IsValid(InTwoSided)) TwoSidedOccluderMaterial = InTwoSided;
}

UWeatherSurfaceComponent::~UWeatherSurfaceComponent() = default;

void UWeatherSurfaceComponent::Bind(USceneCaptureComponent2D* InCapture, UNiagaraComponent* InParticles, UDecalComponent* InDecal)
{
    Capture = InCapture;
    if (IsValid(Capture))
    {
        Capture->bCaptureEveryFrame = false;
        Capture->bCaptureOnMovement = false;
        Capture->bAutoActivate = false;
    }
    Particles = InParticles;
    Decal = InDecal;
    if (IsValid(Decal)) { Decal->SetSortOrder(-10); Decal->SetFadeScreenSize(0.0f); }
    if (IsValid(Decal))
    {
        Decal->SetVisibility(false);
        Decal->SetHiddenInGame(true);
    }
    if (!State) State = MakeShared<FWeatherSurfaceState>();
    if (IsValid(Decal) && Decal->GetDecalMaterial() != SurfaceMID)
        AuthoredDecalMaterial = Decal->GetDecalMaterial();

    UMaterialInterface* Pending = SurfaceParent;
    SurfaceParent = nullptr;
    SetMaterial(Pending);
}

void UWeatherSurfaceComponent::BindCoarseCapture(USceneCaptureComponent2D* InCoarseCapture)
{
    CoarseCapture = InCoarseCapture;
    if (IsValid(CoarseCapture))
    {
        CoarseCapture->bCaptureEveryFrame = false;
        CoarseCapture->bCaptureOnMovement = false;
        CoarseCapture->bAutoActivate = false;
    }
}

void UWeatherSurfaceComponent::SetRadius(float Cm)
{
    if (FMath::IsFinite(Cm) && Cm > 0.f) Radius = FMath::Min(Cm, 3276800.f);
}

void UWeatherSurfaceComponent::InitializeMaterialParameters()
{
    if (!IsValid(SurfaceMID)) return;
    if (State)
    {
        State->bHasPublishedSurfaceMID = false;
    }
    static const FName WeatherStocksName(TEXT("WeatherStocks"));
    static const FName WeatherPatternOffsetName(TEXT("WeatherPatternOffset"));
    static const FName WeatherCombinedGridName(TEXT("WeatherCombinedGrid"));
    static const FName WeatherMapName(TEXT("WeatherMap"));
    static const FName WeatherHistoryGridName(TEXT("WeatherHistoryGrid"));
    SurfaceMID->SetVectorParameterValue(WeatherStocksName, FLinearColor(0.f, 0.f, Radius, 0.f));
    SurfaceMID->SetVectorParameterValue(WeatherPatternOffsetName, FLinearColor(0.f, -1.e9f, 0.f, 0.f));
    SurfaceMID->SetVectorParameterValue(WeatherCombinedGridName, FLinearColor(0.f, 0.f, 0.f, 0.f));
    SurfaceMID->SetVectorParameterValue(WeatherMapName,
        FLinearColor(static_cast<float>(DepthRes), OrthoWidthCm, UniformCeilingBiasCm, 0.f));
    SurfaceMID->SetVectorParameterValue(WeatherHistoryGridName,
        FLinearColor(static_cast<float>(CaptureDepthCm), static_cast<float>(CaptureOffsetZCm), 0.f, 0.f));
    if (IsValid(RealtimeDepthRT))
    {
        SurfaceMID->SetTextureParameterValue(RoofName, RealtimeDepthRT);
        SurfaceMID->SetTextureParameterValue(StocksName, IsValid(CoarseDepthRT) ? CoarseDepthRT.Get() : RealtimeDepthRT.Get());
    }
}

void UWeatherSurfaceComponent::SetMaterial(UMaterialInterface* Parent)
{
    if (!IsValid(Decal)) { SurfaceParent = Parent; return; }
    const auto IsDecal = [](UMaterialInterface* M) { return IsValid(M) && M->GetMaterial() && M->GetMaterial()->MaterialDomain == MD_DeferredDecal; };
    if (IsValid(SurfaceMID) && SurfaceParent == Parent)
    {
        if (Decal->GetDecalMaterial() != SurfaceMID) Decal->SetDecalMaterial(SurfaceMID);
        return;
    }
    SurfaceParent = Parent;
    UMaterialInterface* EffectiveParent = IsDecal(Parent) ? Parent : IsDecal(AuthoredDecalMaterial) ? AuthoredDecalMaterial.Get() : DefaultDecalMaterial.Get();
    if (IsDecal(EffectiveParent))
    {
        EffectiveParent->EnsureIsComplete();
        SurfaceMID = UMaterialInstanceDynamic::Create(EffectiveParent, this);
        if (IsValid(SurfaceMID))
        {
            SurfaceMID->EnsureIsComplete();
        }
    }
    else
    {
        SurfaceMID = nullptr;
    }
    Decal->SetVisibility(false);
    Decal->SetHiddenInGame(true);
    InitializeMaterialParameters();
    Decal->SetDecalMaterial(SurfaceMID);
}

void UWeatherSurfaceComponent::SetRates(float Wet, float Dry, float Accumulate, float Melt)
{
    if (!State) return;
    const bool bClearing = (State->WeatherKind == EWeatherKind::Clear);
    const float BaseDry = FMath::IsFinite(Dry) ? FMath::Max(0.f, Dry) : 0.07f;
    const float BaseMelt = FMath::IsFinite(Melt) ? FMath::Max(0.f, Melt) : 0.015f;
    State->Rates.Wet = FMath::IsFinite(Wet) ? FMath::Max(0.f, Wet) : 0.18f;
    State->Rates.Dry = bClearing ? FMath::Max(BaseDry, 0.25f) : BaseDry;
    State->Rates.Accumulate = FMath::IsFinite(Accumulate) ? FMath::Max(0.f, Accumulate) : 0.025f;
    State->Rates.Melt = bClearing ? FMath::Max(BaseMelt, 0.25f) : BaseMelt;
}

void UWeatherSurfaceComponent::SetPrecipitation(bool Snow, float InIntensity)
{
    if (!State) return;
    const float SafeLevel = FMath::IsFinite(InIntensity) ? FMath::Clamp(InIntensity, 0.f, 1.f) : 0.f;
    State->Intensity = SafeLevel;
    State->WeatherKind = SafeLevel <= 0.f ? EWeatherKind::Clear : (Snow ? EWeatherKind::Snow : EWeatherKind::Rain);

    // Only clear water ripples immediately when switching directly from rain to snow;
    // when rain ends into Clear, let SmoothedRippleRain fade out gracefully in Update().
    if (State->WeatherKind == EWeatherKind::Snow)
    {
        State->SmoothedRippleRain = 0.f;
        if (IsValid(ShaderLibraryMPC))
        {
            if (UWorld* World = GetWorld())
            {
                if (UMaterialParameterCollectionInstance* MPCInst = World->GetParameterCollectionInstance(ShaderLibraryMPC))
                {
                    ClearRainRippleMPC(MPCInst);
                }
            }
        }
    }
}

void UWeatherSurfaceComponent::SetWaterBounds(const TArray<FWeatherWaterBox>& InBounds)
{
    if (!State) return;
    bool bChanged = State->WaterBoxes.Num() != InBounds.Num();
    if (!bChanged)
    {
        for (int32 I = 0; I < InBounds.Num(); ++I)
        {
            if (!State->WaterBoxes[I].Equals(InBounds[I])) { bChanged = true; break; }
        }
    }
    if (!bChanged) return;
    State->WaterBoxes = InBounds;
    State->bOccluderMeshDirty = true;
}

float UWeatherSurfaceComponent::GetCoverage() const
{
    return State ? FMath::Max(State->Open.Water, State->Open.Snow) : 0.f;
}

bool UWeatherSurfaceComponent::HasDeposits() const
{
    return State && GetCoverage() > 0.03f;
}

bool UWeatherSurfaceComponent::HasRainImage() const
{
    return State && IsValid(RealtimeDepthRT) && State->bHasCaptured;
}

UTextureRenderTarget2D* UWeatherSurfaceComponent::GetRoofDepthRenderTarget() const
{
    return (State && State->bHasCaptured && IsValid(RealtimeDepthRT)) ? RealtimeDepthRT.Get() : nullptr;
}

FWeatherOcclusionView UWeatherSurfaceComponent::GetOcclusionView() const
{
    check(IsInGameThread());
    FWeatherOcclusionView View;
    if (State)
    {
        View.WaterBoxes = MakeArrayView(State->WaterBoxes);
        View.bWaterEnabled = State->bWaterEnabled;
        View.WaterHeight = State->WaterHeightWorldZ;
        if (State->CpuDepthWidth > 0 && State->CpuDepthHeight > 0
            && int64(State->CpuDepthWidth) * State->CpuDepthHeight == State->CpuRoofDepth.Num())
        {
            View.CaptureOrigin = State->CpuCaptureOrigin - State->LastWorldShift;
            View.Width = State->CpuDepthWidth;
            View.Height = State->CpuDepthHeight;
            View.RoofDepth = MakeArrayView(State->CpuRoofDepth);
        }
        if (State->CpuCoarseDepthWidth > 0 && State->CpuCoarseDepthHeight > 0
            && State->CpuCoarseOrthoWidthCm > OrthoWidthCm
            && int64(State->CpuCoarseDepthWidth) * State->CpuCoarseDepthHeight == State->CpuCoarseRoofDepth.Num())
        {
            View.CoarseCaptureOrigin = State->CpuCoarseCaptureOrigin - State->LastWorldShift;
            View.CoarseWidth = State->CpuCoarseDepthWidth;
            View.CoarseHeight = State->CpuCoarseDepthHeight;
            View.CoarseOrthoWidthCm = State->CpuCoarseOrthoWidthCm;
            View.CoarseRoofDepth = MakeArrayView(State->CpuCoarseRoofDepth);
        }
    }
    return View;
}

bool FWeatherOcclusionView::IsUnderwater(const FVector& WorldPos) const
{
    if (bWaterEnabled && WorldPos.Z <= WaterHeight + 5.0) return true;
    for (const FWeatherWaterBox& Box : WaterBoxes)
    {
        // Undo rotation before non-uniform scale. Inverting a composed FTransform can
        // swap that order and incorrectly submerge the observer beside a tilted box.
        const FVector Local = Box.LocalToWorld.InverseTransformPosition(WorldPos);
        if (FMath::Abs(Local.X) <= Box.HalfExtent.X
            && FMath::Abs(Local.Y) <= Box.HalfExtent.Y
            && Local.Z <= Box.HalfExtent.Z + 5.0)
        {
            return true;
        }
    }
    return false;
}

bool FWeatherOcclusionView::BlocksPrecipitation(const FVector& WorldPos) const
{
    if (IsUnderwater(WorldPos)) return true;

    auto TestCascade = [&WorldPos](const TConstArrayView<FFloat16>& DepthMap, const int32 MapW, const int32 MapH,
        const FVector& Origin, const double CascadeWidthCm, const float MinBiasCm, bool& bOutInsideBounds) -> bool
    {
        bOutInsideBounds = false;
        if (MapW <= 0 || MapH <= 0 || CascadeWidthCm <= 0.0 || int64(MapW) * MapH != DepthMap.Num()) return false;
        const FVector D = WorldPos - Origin;
        const double InvWidth = 1.0 / CascadeWidthCm;
        const double U = 0.5 + D.Y * InvWidth;
        const double V = 0.5 - D.X * InvWidth;
        if (!(U >= 0.0 && U < 1.0 && V >= 0.0 && V < 1.0)) return false;
        bOutInsideBounds = true;

        auto TexelBlocks = [&](const int32 TX, const int32 TY) -> bool
        {
            if (TX < 0 || TX >= MapW || TY < 0 || TY >= MapH) return false;
            const float RawDepth = DepthMap[TY * MapW + TX].GetFloat();
            if (!(RawDepth > 0.f && RawDepth < CaptureDepthCm - SL_ROOF_FAR_GUARD_CM)) return false;
            const float Bias = RawDepth >= SL_ROOF_COARSE_DEPTH_CM ? FMath::Max(MinBiasCm, SL_ROOF_COARSE_BIAS_CM) : MinBiasCm;
            return static_cast<float>(D.Z) < static_cast<float>(CaptureOffsetZCm) - RawDepth - Bias;
        };

        const int32 PX = static_cast<int32>(U * MapW);
        const int32 PY = static_cast<int32>(V * MapH);
        if (!TexelBlocks(PX, PY)) return false;

        const double TexelCm = CascadeWidthCm / FMath::Max(static_cast<double>(MapW), 1.0);
        const int32 Step = FMath::Clamp(FMath::CeilToInt(static_cast<double>(SL_ROOF_MIN_SIZE_CM) / (2.0 * FMath::Max(TexelCm, 1.0))), 1, 4);
        const bool bHasXSpan = TexelBlocks(PX - Step, PY) || TexelBlocks(PX + Step, PY);
        const bool bHasYSpan = TexelBlocks(PX, PY - Step) || TexelBlocks(PX, PY + Step);
        return bHasXSpan && bHasYSpan;
    };

    bool bInsideNear = false;
    const bool bNearBlocked = TestCascade(RoofDepth, Width, Height, CaptureOrigin,
        static_cast<double>(OrthoWidthCm), UniformCeilingBiasCm, bInsideNear);
    if (bInsideNear)
    {
        return bNearBlocked;
    }

    if (CoarseOrthoWidthCm > OrthoWidthCm && CoarseWidth > 0 && CoarseHeight > 0)
    {
        bool bInsideCoarse = false;
        const float CoarseTexelCm = CoarseOrthoWidthCm / static_cast<float>(CoarseWidth);
        const float CoarseBias = FMath::Max(UniformCeilingBiasCm, FMath::Min(CoarseTexelCm * 0.025f + UniformCeilingBiasCm, 72.0f));
        return TestCascade(CoarseRoofDepth, CoarseWidth, CoarseHeight, CoarseCaptureOrigin,
            static_cast<double>(CoarseOrthoWidthCm), CoarseBias, bInsideCoarse);
    }
    return false;
}

void UWeatherSurfaceComponent::EnsureRealtimeDepthCapture()
{
    if (!IsValid(Capture) || !GetWorld() || !GetWorld()->Scene) return;
    if (IsValid(RealtimeDepthRT)) return;

    // Prefer the shared /ShaderLibrary/Decals/RT_Depth asset so materials referencing it directly
    // via TextureObject (such as MF_WaterRainRipple / M_Water) automatically receive live roof depth.
    static constexpr TCHAR SharedRoofDepthPath[] = TEXT("/ShaderLibrary/Decals/RT_Depth.RT_Depth");
    RealtimeDepthRT = LoadObject<UTextureRenderTarget2D>(nullptr, SharedRoofDepthPath);
    const bool bLoadedSharedAsset = IsValid(RealtimeDepthRT);
    if (!bLoadedSharedAsset)
    {
        RealtimeDepthRT = NewObject<UTextureRenderTarget2D>(this);
    }
    if (!IsValid(RealtimeDepthRT)) return;

    // For a loaded shared RT asset, preserve its existing RHI resource whenever it is already a
    // valid square PF_R16F target so static TextureObject references in M_Water never hold a stale SRV.
    const bool bValidSquareR16F = RealtimeDepthRT->GameThread_GetRenderTargetResource() != nullptr
        && RealtimeDepthRT->GetFormat() == PF_R16F
        && RealtimeDepthRT->SizeX >= 16
        && RealtimeDepthRT->SizeX == RealtimeDepthRT->SizeY;
    const bool bNeedsInit = bLoadedSharedAsset
        ? !bValidSquareR16F
        : (!bValidSquareR16F || RealtimeDepthRT->SizeX != DepthRes || !RealtimeDepthRT->bForceLinearGamma);

    RealtimeDepthRT->ClearColor = FLinearColor(static_cast<float>(CaptureDepthCm), 0.f, 0.f, 0.f);
    if (bNeedsInit)
    {
        RealtimeDepthRT->RenderTargetFormat = RTF_R16f;
        RealtimeDepthRT->bAutoGenerateMips = false;
        RealtimeDepthRT->Filter = TF_Nearest;
        RealtimeDepthRT->AddressX = TA_Clamp;
        RealtimeDepthRT->AddressY = TA_Clamp;
        RealtimeDepthRT->InitCustomFormat(DepthRes, DepthRes, PF_R16F, true);
        RealtimeDepthRT->UpdateResourceImmediate(true);
    }
    else if (FTextureRenderTargetResource* ExistingRes = RealtimeDepthRT->GameThread_GetRenderTargetResource())
    {
        // Clear reused shared RT_Depth to far/open sky so frame 0 never samples stale/zeroed pixels.
        const FLinearColor FarClearColor(static_cast<float>(CaptureDepthCm), 0.f, 0.f, 0.f);
        ENQUEUE_RENDER_COMMAND(ClearWeatherRoofDepthRT)(
            [ExistingRes, FarClearColor, KeepAlive = TStrongObjectPtr<UTextureRenderTarget2D>(RealtimeDepthRT)](FRHICommandListImmediate& RHICmdList)
            {
                FRHITexture* Tex = KeepAlive.IsValid() ? ExistingRes->GetRenderTargetTexture() : nullptr;
                if (!Tex) return;
                FRDGBuilder Graph(RHICmdList);
                FRDGTextureRef Target = Graph.RegisterExternalTexture(CreateRenderTarget(Tex, TEXT("WeatherRoofDepthInitClear")));
                AddClearRenderTargetPass(Graph, Target, FarClearColor);
                Graph.SetTextureAccessFinal(Target, ERHIAccess::SRVMask);
                Graph.Execute();
            });
    }

    ConfigureDepthSceneCapture(Capture, RealtimeDepthRT, OrthoWidthCm, true);

    if (IsValid(SurfaceMID))
    {
        SurfaceMID->SetTextureParameterValue(RoofName, RealtimeDepthRT);
        SurfaceMID->SetTextureParameterValue(StocksName, IsValid(CoarseDepthRT) ? CoarseDepthRT.Get() : RealtimeDepthRT.Get());
    }
    if (State)
    {
        State->LastPublishedParticleRT.Reset();
        State->bHasPublishedMPC = false;
        State->bHasPublishedCaptureMPC = false;
    }
}

void UWeatherSurfaceComponent::EnsureCoarseDepthCapture()
{
    if (!IsValid(CoarseCapture) || !GetWorld() || !GetWorld()->Scene) return;
    if (IsValid(CoarseDepthRT)) return;

    CoarseDepthRT = NewObject<UTextureRenderTarget2D>(this);
    if (!IsValid(CoarseDepthRT)) return;
    CoarseDepthRT->RenderTargetFormat = RTF_R16f;
    CoarseDepthRT->bAutoGenerateMips = false;
    CoarseDepthRT->Filter = TF_Nearest;
    CoarseDepthRT->AddressX = TA_Clamp;
    CoarseDepthRT->AddressY = TA_Clamp;
    CoarseDepthRT->ClearColor = FLinearColor(static_cast<float>(CaptureDepthCm), 0.f, 0.f, 0.f);
    CoarseDepthRT->InitCustomFormat(CoarseDepthRes, CoarseDepthRes, PF_R16F, true);
    CoarseDepthRT->UpdateResourceImmediate(true);

    ConfigureDepthSceneCapture(CoarseCapture, CoarseDepthRT, ComputeCoarseOrthoWidthCm(Radius), false);

    if (IsValid(SurfaceMID))
    {
        SurfaceMID->SetTextureParameterValue(StocksName, CoarseDepthRT);
    }
}

void UWeatherSurfaceComponent::RebuildCaptureOccluderMesh()
{
    if (!State || !State->bOccluderMeshDirty) return;
    State->bOccluderMeshDirty = false;
    if (State->WaterBoxes.IsEmpty())
    {
        if (IsValid(CaptureOccluderMesh))
        {
            CaptureOccluderMesh->ClearAllMeshSections();
            CaptureOccluderMesh->SetVisibility(false);
        }
        return;
    }
    if (!IsValid(CaptureOccluderMesh))
    {
        AActor* OwnerActor = GetOwner();
        if (!IsValid(OwnerActor)) return;
        CaptureOccluderMesh = NewObject<UProceduralMeshComponent>(OwnerActor, TEXT("WeatherCaptureOccluderMesh"));
        if (!IsValid(CaptureOccluderMesh)) return;
        CaptureOccluderMesh->SetMobility(EComponentMobility::Movable);
        CaptureOccluderMesh->SetAbsolute(true, true, true);
        CaptureOccluderMesh->SetWorldLocationAndRotation(FVector::ZeroVector, FQuat::Identity);
        CaptureOccluderMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
        CaptureOccluderMesh->SetGenerateOverlapEvents(false);
        CaptureOccluderMesh->SetCanEverAffectNavigation(false);
        CaptureOccluderMesh->SetCastShadow(false);
        CaptureOccluderMesh->SetReceivesDecals(false);
        CaptureOccluderMesh->SetVisibleInSceneCaptureOnly(true);
        if (IsValid(OpaqueOccluderMaterial))
        {
            CaptureOccluderMesh->SetMaterial(0, OpaqueOccluderMaterial);
        }
        OwnerActor->AddInstanceComponent(CaptureOccluderMesh);
        CaptureOccluderMesh->SetupAttachment(OwnerActor->GetRootComponent());
        CaptureOccluderMesh->RegisterComponent();
    }

    TArray<FVector> Verts;
    TArray<int32> Tris;
    Verts.Reserve(State->WaterBoxes.Num() * 4);
    Tris.Reserve(State->WaterBoxes.Num() * 12);

    // Local water actors: place occluder 15 cm BELOW TopZ so underwater terrain is masked out
    // while the water surface itself (at TopZ) still receives rain ripples unless under a roof.
    for (const FWeatherWaterBox& Box : State->WaterBoxes)
    {
        const FVector E = Box.HalfExtent;
        const double SurfaceZ = Box.TopZ - 15.0;
        FVector C0 = Box.LocalToWorld.TransformPosition(FVector(-E.X, -E.Y, E.Z)); C0.Z = SurfaceZ;
        FVector C1 = Box.LocalToWorld.TransformPosition(FVector( E.X, -E.Y, E.Z)); C1.Z = SurfaceZ;
        FVector C2 = Box.LocalToWorld.TransformPosition(FVector( E.X,  E.Y, E.Z)); C2.Z = SurfaceZ;
        FVector C3 = Box.LocalToWorld.TransformPosition(FVector(-E.X,  E.Y, E.Z)); C3.Z = SurfaceZ;
        const int32 Base = Verts.Num();
        Verts.Append({C0, C1, C2, C3});
        Tris.Append({Base, Base + 1, Base + 2, Base, Base + 2, Base + 3,
                     Base, Base + 2, Base + 1, Base, Base + 3, Base + 2});
    }

    CaptureOccluderMesh->CreateMeshSection_LinearColor(0, Verts, Tris, {}, {}, {}, {}, false, false);
    if (IsValid(OpaqueOccluderMaterial))
    {
        CaptureOccluderMesh->SetMaterial(0, OpaqueOccluderMaterial);
    }
    CaptureOccluderMesh->SetVisibility(true);
}

UMaterialInterface* UWeatherSurfaceComponent::ResolveTwoSidedOccluderMaterial()
{
    if (IsValid(TwoSidedOccluderMaterial))
    {
        return TwoSidedOccluderMaterial.Get();
    }
    return OpaqueOccluderMaterial.Get();
}

void UWeatherSurfaceComponent::ClearRoofCaptureProxies()
{
    AActor* OwnerActor = GetOwner();
    for (TObjectPtr<UStaticMeshComponent>& Proxy : RoofCaptureProxies)
    {
        if (IsValid(Proxy))
        {
            if (IsValid(OwnerActor))
            {
                OwnerActor->RemoveInstanceComponent(Proxy);
            }
            if (Proxy->IsRegistered())
            {
                Proxy->UnregisterComponent();
            }
            Proxy->DestroyComponent();
        }
    }
    RoofCaptureProxies.Reset();
    if (State)
    {
        State->LastProxySignature = 0;
        State->bProxySignatureValid = false;
    }
}

void UWeatherSurfaceComponent::SyncRoofCaptureProxies(const FVector& SnappedCapture)
{
    if (!State) return;
    AActor* OwnerActor = GetOwner();
    if (!IsValid(OwnerActor) || !IsValid(OwnerActor->GetRootComponent())) return;

    const double CaptureHalfExtent = OrthoWidthCm * 0.5 + 1800.0;

    struct FProxySpec
    {
        UStaticMeshComponent* Source = nullptr;
        UStaticMesh* Mesh = nullptr;
        FRoofCaptureProxyNeeds Needs;
        TArray<FTransform> LocalInstances;
    };

    TArray<FProxySpec> ActiveSpecs;
    uint64 Signature = 14695981039346656037ull;
    auto MixHash = [&Signature](const uint64 Value)
    {
        Signature ^= Value;
        Signature *= 1099511628211ull;
    };
    // Hash only the active proxy specs (not SnappedCapture) so moving within the same
    // candidate set never destroys and recreates proxy components on the game thread.

    for (const TWeakObjectPtr<UStaticMeshComponent>& WeakSMC : State->CachedProxyCandidateComponents)
    {
        UStaticMeshComponent* SourceSMC = WeakSMC.Get();
        if (!IsValid(SourceSMC)) continue;

        const FRoofCaptureProxyNeeds Needs = InspectRoofCaptureNeeds(SourceSMC);
        if (!Needs.RequiresProxy()) continue;

        const FBoxSphereBounds WorldBounds = SourceSMC->Bounds;
        if (FMath::Abs(WorldBounds.Origin.X - SnappedCapture.X) > CaptureHalfExtent + WorldBounds.BoxExtent.X
            || FMath::Abs(WorldBounds.Origin.Y - SnappedCapture.Y) > CaptureHalfExtent + WorldBounds.BoxExtent.Y)
        {
            continue;
        }

        UStaticMesh* Mesh = SourceSMC->GetStaticMesh();
        if (!IsValid(Mesh)) continue;

        FProxySpec Spec;
        Spec.Source = SourceSMC;
        Spec.Mesh = Mesh;
        Spec.Needs = Needs;

        if (const UInstancedStaticMeshComponent* SourceISM = Cast<UInstancedStaticMeshComponent>(SourceSMC))
        {
            const int32 InstanceCount = SourceISM->GetInstanceCount();
            if (InstanceCount <= 0) continue;

            const double MeshRadius = FMath::Max(0.0, static_cast<double>(Mesh->GetBounds().SphereRadius));
            const FTransform CompToWorld = SourceISM->GetComponentTransform();
            const FVector CompMaxScale = CompToWorld.GetScale3D().GetAbs();
            const double CompScaleMax = FMath::Max(1.0, CompMaxScale.GetMax());

            Spec.LocalInstances.Reserve(FMath::Min(InstanceCount, 64));
            for (int32 Idx = 0; Idx < InstanceCount; ++Idx)
            {
                FTransform LocalXform;
                if (!SourceISM->GetInstanceTransform(Idx, LocalXform, false)) continue;
                const FVector WorldPos = CompToWorld.TransformPosition(LocalXform.GetLocation());
                const double InstScaleMax = FMath::Max(1.0, LocalXform.GetScale3D().GetAbs().GetMax());
                const double Reach = CaptureHalfExtent + MeshRadius * CompScaleMax * InstScaleMax;
                if (FMath::Abs(WorldPos.X - SnappedCapture.X) <= Reach
                    && FMath::Abs(WorldPos.Y - SnappedCapture.Y) <= Reach)
                {
                    Spec.LocalInstances.Add(LocalXform);
                }
            }
            if (Spec.LocalInstances.IsEmpty()) continue;

            MixHash(reinterpret_cast<uintptr_t>(SourceSMC));
            MixHash(reinterpret_cast<uintptr_t>(Mesh));
            MixHash(static_cast<uint64>(Spec.LocalInstances.Num()));
            MixHash(static_cast<uint64>(InstanceCount));
            const FVector Loc = CompToWorld.GetLocation();
            MixHash(static_cast<uint64>(FMath::RoundToInt64(Loc.X)));
            MixHash(static_cast<uint64>(FMath::RoundToInt64(Loc.Y)));
            MixHash(static_cast<uint64>(FMath::RoundToInt64(Loc.Z)));
        }
        else
        {
            const FTransform CompToWorld = SourceSMC->GetComponentTransform();
            const FVector Loc = CompToWorld.GetLocation();
            MixHash(reinterpret_cast<uintptr_t>(SourceSMC));
            MixHash(reinterpret_cast<uintptr_t>(Mesh));
            MixHash(static_cast<uint64>(FMath::RoundToInt64(Loc.X)));
            MixHash(static_cast<uint64>(FMath::RoundToInt64(Loc.Y)));
            MixHash(static_cast<uint64>(FMath::RoundToInt64(Loc.Z)));
        }

        ActiveSpecs.Add(MoveTemp(Spec));
    }

    if (State->bProxySignatureValid && State->LastProxySignature == Signature && RoofCaptureProxies.Num() == ActiveSpecs.Num())
    {
        return;
    }

    ClearRoofCaptureProxies();
    State->LastProxySignature = Signature;
    State->bProxySignatureValid = true;

    if (ActiveSpecs.IsEmpty())
    {
        return;
    }

    UMaterialInterface* TwoSidedMat = ResolveTwoSidedOccluderMaterial();
    UMaterialInterface* FallbackOpaque = IsValid(TwoSidedMat) ? TwoSidedMat : OpaqueOccluderMaterial.Get();

    auto ConfigureProxyCommon = [&](UStaticMeshComponent* Proxy, const FProxySpec& Spec)
    {
        Proxy->SetMobility(EComponentMobility::Movable);
        Proxy->SetAbsolute(true, true, true);
        Proxy->SetWorldTransform(Spec.Source->GetComponentTransform());
        Proxy->SetStaticMesh(Spec.Mesh);
        // ForcedLodModel is 1-based in UE (1 = LOD 0), bypassing ortho/HISM impostor LOD collapse.
        Proxy->SetForcedLodModel(1);
        Proxy->bNeverDistanceCull = true;
        Proxy->LDMaxDrawDistance = 0.0f;
        Proxy->SetCachedMaxDrawDistance(0.0f);
        Proxy->SetCollisionEnabled(ECollisionEnabled::NoCollision);
        Proxy->SetGenerateOverlapEvents(false);
        Proxy->SetCanEverAffectNavigation(false);
        Proxy->SetCastShadow(false);
        Proxy->SetReceivesDecals(false);
        Proxy->bAffectDistanceFieldLighting = false;
        Proxy->bAffectDynamicIndirectLighting = false;
        Proxy->SetVisibleInSceneCaptureOnly(true);

        // Override every slot on the capture-only proxy with a single lightweight opaque occluder
        // so depth capture skips masked alpha-clip and translucent shading entirely.
        if (IsValid(FallbackOpaque))
        {
            const int32 NumMats = FMath::Max(Spec.Source->GetNumMaterials(), Spec.Mesh->GetStaticMaterials().Num());
            for (int32 Slot = 0; Slot < NumMats; ++Slot)
            {
                Proxy->SetMaterial(Slot, FallbackOpaque);
            }
        }
    };

    RoofCaptureProxies.Reserve(ActiveSpecs.Num());
    for (const FProxySpec& Spec : ActiveSpecs)
    {
        UStaticMeshComponent* Proxy = nullptr;
        if (!Spec.LocalInstances.IsEmpty())
        {
            UInstancedStaticMeshComponent* ISMProxy = NewObject<UInstancedStaticMeshComponent>(OwnerActor);
            if (!IsValid(ISMProxy)) continue;
            ConfigureProxyCommon(ISMProxy, Spec);
            ISMProxy->SetCullDistances(0, 0);
            ISMProxy->AddInstances(Spec.LocalInstances, false, false);
            Proxy = ISMProxy;
        }
        else
        {
            Proxy = NewObject<UStaticMeshComponent>(OwnerActor);
            if (!IsValid(Proxy)) continue;
            ConfigureProxyCommon(Proxy, Spec);
        }

        OwnerActor->AddInstanceComponent(Proxy);
        Proxy->SetupAttachment(OwnerActor->GetRootComponent());
        Proxy->RegisterComponent();
        RoofCaptureProxies.Add(Proxy);
    }
}

namespace
{
    void PollSingleReadback(
        const TSharedPtr<FWeatherRoofReadback, ESPMode::ThreadSafe>& Job,
        TArray<FFloat16>& OutDepth,
        FVector& OutOrigin,
        int32& OutWidth,
        int32& OutHeight,
        float* OutOrthoWidthCm,
        bool& bOutRetryFlag)
    {
        if (!Job) return;
        const int32 Res = Job->Resolution;
        switch (Job->Phase.load())
        {
        case ERoofCopyPhase::Ready:
            Swap(OutDepth, Job->Staging);
            OutOrigin = Job->AbsoluteOrigin;
            OutWidth = OutHeight = Res;
            if (OutOrthoWidthCm) *OutOrthoWidthCm = Job->OrthoWidthCm;
            Job->Phase.store(ERoofCopyPhase::Idle);
            return;
        case ERoofCopyPhase::Failed:
            bOutRetryFlag = true;
            Job->Phase.store(ERoofCopyPhase::Idle);
            return;
        case ERoofCopyPhase::Submitted:
            break;
        default:
            return;
        }

        // A failed submission on the render thread must not be overwritten by the game thread.
        ERoofCopyPhase Expected = ERoofCopyPhase::Submitted;
        if (!Job->Phase.compare_exchange_strong(Expected, ERoofCopyPhase::PollQueued)) return;
        ENQUEUE_RENDER_COMMAND(PollWeatherRoofReadback)(
            [Job, Res](FRHICommandListImmediate&)
            {
                if (Job->Phase.load() != ERoofCopyPhase::PollQueued) return;
                if (!Job->GPU.IsReady())
                {
                    Job->Phase.store(ERoofCopyPhase::Submitted);
                    return;
                }
                int32 Pitch = 0;
                int32 Rows = 0;
                const FFloat16* Pixels = static_cast<const FFloat16*>(Job->GPU.Lock(Pitch, &Rows));
                const bool bComplete = Pixels && Pitch >= Res && (Rows == 0 || Rows >= Res);
                if (bComplete)
                {
                    Job->Staging.SetNumUninitialized(Res * Res);
                    for (int32 Y = 0; Y < Res; ++Y)
                    {
                        FMemory::Memcpy(Job->Staging.GetData() + Y * Res,
                            Pixels + static_cast<SIZE_T>(Y) * Pitch, Res * sizeof(FFloat16));
                    }
                }
                if (Pixels) Job->GPU.Unlock();
                Job->Phase.store(bComplete ? ERoofCopyPhase::Ready : ERoofCopyPhase::Failed);
            });
    }

    void SubmitSingleReadback(
        TSharedPtr<FWeatherRoofReadback, ESPMode::ThreadSafe>& JobSlot,
        const TCHAR* ReadbackName,
        const TCHAR* RDGName,
        UTextureRenderTarget2D* TargetRT,
        const int32 Res,
        const FVector& AbsoluteOrigin,
        const float CascadeOrthoWidthCm,
        bool& bOutNeedsReadback)
    {
        if (!IsValid(TargetRT)) return;
        if (!JobSlot) JobSlot = MakeShared<FWeatherRoofReadback, ESPMode::ThreadSafe>(ReadbackName, Res);
        const auto Job = JobSlot;
        if (Job->Phase.load() != ERoofCopyPhase::Idle) return;
        FTextureRenderTargetResource* Resource = TargetRT->GameThread_GetRenderTargetResource();
        if (!Resource) return;
        Job->AbsoluteOrigin = AbsoluteOrigin;
        Job->OrthoWidthCm = CascadeOrthoWidthCm;
        Job->Phase.store(ERoofCopyPhase::Submitted);
        bOutNeedsReadback = false;

        // Root the owner through command execution. Resource release/reinitialization runs later in the render queue.
        ENQUEUE_RENDER_COMMAND(CopyWeatherRoofDepthToReadback)(
            [Job, Resource, Res, RDGName, KeepAlive = TStrongObjectPtr<UTextureRenderTarget2D>(TargetRT)](FRHICommandListImmediate& RHICmdList)
            {
                FRHITexture* Texture = KeepAlive.IsValid() ? Resource->GetRenderTargetTexture() : nullptr;
                if (!Texture || Texture->GetFormat() != PF_R16F || Texture->GetSizeX() != Res || Texture->GetSizeY() != Res)
                {
                    Job->Phase.store(ERoofCopyPhase::Failed);
                    return;
                }
                FRDGBuilder Graph(RHICmdList);
                FRDGTextureRef Source = Graph.RegisterExternalTexture(CreateRenderTarget(Texture, RDGName));
                AddEnqueueCopyPass(Graph, &Job->GPU, Source, FResolveRect(0, 0, Res, Res), 0);
                Graph.SetTextureAccessFinal(Source, ERHIAccess::SRVMask);
                Graph.Execute();
            });
    }
}

void UWeatherSurfaceComponent::PollAsyncDepthReadback()
{
    if (!State) return;
    FWeatherSurfaceState& S = *State;
    PollSingleReadback(S.Readback, S.CpuRoofDepth, S.CpuCaptureOrigin, S.CpuDepthWidth, S.CpuDepthHeight,
        nullptr, S.bNeedsReadbackAfterCapture);
    PollSingleReadback(S.CoarseReadback, S.CpuCoarseRoofDepth, S.CpuCoarseCaptureOrigin, S.CpuCoarseDepthWidth,
        S.CpuCoarseDepthHeight, &S.CpuCoarseOrthoWidthCm, S.bNeedsCoarseReadbackAfterCapture);
}

void UWeatherSurfaceComponent::RequestAsyncDepthReadback(const FVector& AbsoluteOrigin)
{
    if (!State || !IsValid(RealtimeDepthRT)) return;
    SubmitSingleReadback(State->Readback, TEXT("WeatherRoofDepthReadback"), TEXT("WeatherRoofDepth"),
        RealtimeDepthRT.Get(), RealtimeDepthRT->SizeX > 0 ? RealtimeDepthRT->SizeX : DepthRes, AbsoluteOrigin, OrthoWidthCm, State->bNeedsReadbackAfterCapture);
}

void UWeatherSurfaceComponent::RequestAsyncCoarseDepthReadback(const FVector& AbsoluteOrigin, const float CoarseOrthoWidthCm)
{
    if (!State || !IsValid(CoarseDepthRT)) return;
    SubmitSingleReadback(State->CoarseReadback, TEXT("WeatherCoarseRoofDepthReadback"), TEXT("WeatherCoarseRoofDepth"),
        CoarseDepthRT.Get(), CoarseDepthRes, AbsoluteOrigin, CoarseOrthoWidthCm, State->bNeedsCoarseReadbackAfterCapture);
}

void UWeatherSurfaceComponent::ReleaseMaps()
{
    auto DetachCapture = [](USceneCaptureComponent2D* Cap)
    {
        if (IsValid(Cap))
        {
            Cap->TextureTarget = nullptr;
            Cap->bAlwaysPersistRenderingState = false;
            Cap->HiddenActors.Empty();
            Cap->HiddenComponents.Empty();
        }
    };
    DetachCapture(Capture);
    DetachCapture(CoarseCapture);
    if (IsValid(Decal))
    {
        Decal->SetVisibility(false);
        Decal->SetHiddenInGame(true);
    }
    if (IsValid(SurfaceMID))
    {
        static const FName WeatherStocksParam(TEXT("WeatherStocks"));
        static const FName CombinedGridParam(TEXT("WeatherCombinedGrid"));
        SurfaceMID->SetVectorParameterValue(WeatherStocksParam, FLinearColor(0.f, 0.f, 1.f, 0.f));
        SurfaceMID->SetVectorParameterValue(CombinedGridParam, FLinearColor(-1.f, 0.f, 0.f, 0.f));
        SurfaceMID->SetTextureParameterValue(RoofName, nullptr);
        SurfaceMID->SetTextureParameterValue(StocksName, nullptr);
    }
    if (IsValid(ParticleMID))
    {
        ParticleMID->SetTextureParameterValue(RoofName, nullptr);
    }
    RealtimeDepthRT = nullptr;
    CoarseDepthRT = nullptr;
    if (IsValid(CaptureOccluderMesh))
    {
        CaptureOccluderMesh->ClearAllMeshSections();
        CaptureOccluderMesh->SetVisibility(false);
    }
    ClearRoofCaptureProxies();
    if (IsValid(ShaderLibraryMPC))
    {
        if (UWorld* World = GetWorld())
        {
            if (UMaterialParameterCollectionInstance* MPCInst = World->GetParameterCollectionInstance(ShaderLibraryMPC))
            {
                WriteWeatherSurfaceMPC(MPCInst, FLinearColor(0.f, 0.f, 0.f, 0.f), 0.f, true);
            }
        }
    }
    if (State)
    {
        State->ReleaseReadback();
        State->bHasCaptured = false;
        State->CaptureWarmupFrames = 0;
        State->bHasPublishedMPC = false;
        State->bHasPublishedCaptureMPC = false;
        State->bHasCoarseCaptured = false;
        State->LastCoarseOrthoWidthCm = 0.f;
        State->NextSceneScanTime = -1.0;
        State->NextPeriodicRecaptureTime = -1.0;
        State->NextCoarseRecaptureTime = -1.0;
        State->LastNearCaptureTime = -1.0;
        State->ActorsToInspect.Empty();
        State->NextHiddenActors.Empty();
        State->NextHiddenImpostors.Empty();
        State->NextProxyCandidates.Empty();
        State->NextActorIndex = 0;
        State->CachedHiddenActors.Empty();
        State->CachedHiddenImpostorComponents.Empty();
        State->CachedProxyCandidateComponents.Empty();
        State->bOccluderMeshDirty = !State->WaterBoxes.IsEmpty();
    }
}

void UWeatherSurfaceComponent::EndPlay(const EEndPlayReason::Type Reason)
{
    if (IsValid(Particles)) Particles->DeactivateImmediate();
    if (IsValid(Decal)) Decal->SetDecalMaterial(nullptr);
    ReleaseMaps();
    if (IsValid(CaptureOccluderMesh))
    {
        if (AActor* OwnerActor = GetOwner()) OwnerActor->RemoveInstanceComponent(CaptureOccluderMesh);
        CaptureOccluderMesh->UnregisterComponent();
        CaptureOccluderMesh->DestroyComponent();
        CaptureOccluderMesh = nullptr;
    }
    SurfaceMID = nullptr;
    ParticleMID = nullptr;
    ParticleMIDParent = nullptr;
    SurfaceParent = nullptr;
    AuthoredDecalMaterial = nullptr;
    State.Reset();
    Super::EndPlay(Reason);
}

void UWeatherSurfaceComponent::Update(const FVector& Camera, const FVector& Forward, float Dt)
{
    UWorld* World = GetWorld();
    if (!State || !World || World->GetNetMode() == NM_DedicatedServer
        || Camera.ContainsNaN() || !FMath::IsFinite(Dt) || Dt <= 0.f)
    {
        return;
    }

    FWeatherSurfaceState& S = *State;
    S.ElapsedTime += Dt;
    if (S.bHasCaptured && S.CaptureWarmupFrames < 4)
    {
        ++S.CaptureWarmupFrames;
    }
    const bool bDepthWarm = IsValid(RealtimeDepthRT) && S.bHasCaptured && S.CaptureWarmupFrames >= 2;
    if (S.WeatherKind == EWeatherKind::Clear || bDepthWarm)
    {
        WeatherCapturePolicy::Advance(S.Open, S.WeatherKind, S.Intensity, true, Dt, 1.f, S.Rates);
    }
    const float TargetRippleRain = (bDepthWarm && S.WeatherKind == EWeatherKind::Rain && S.Intensity > 0.001f)
        ? S.Intensity : 0.0f;
    S.SmoothedRippleRain = FMath::FInterpConstantTo(S.SmoothedRippleRain, TargetRippleRain, Dt, 1.0f / 3.5f);

    if (S.WeatherKind == EWeatherKind::Clear && !HasDeposits())
    {
        if (IsValid(RealtimeDepthRT))
        {
            ReleaseMaps();
        }
        else if (IsValid(ShaderLibraryMPC))
        {
            if (UMaterialParameterCollectionInstance* MPCInst = World->GetParameterCollectionInstance(ShaderLibraryMPC))
            {
                WriteWeatherSurfaceMPC(MPCInst, FLinearColor(0.f, 0.f, 0.f, 0.f), 0.f, true);
            }
        }
        return;
    }

    EnsureRealtimeDepthCapture();
    EnsureCoarseDepthCapture();
    PollAsyncDepthReadback();

    const FVector Shift(World->OriginLocation);
    const bool bWorldShifted = Shift != S.LastWorldShift;
    S.LastWorldShift = Shift;
    if (IsValid(ShaderLibraryMPC))
    {
        if (UMaterialParameterCollectionInstance* MPCInst = World->GetParameterCollectionInstance(ShaderLibraryMPC))
        {
            static const FName WaterParamsName(TEXT("WaterParams"));
            FLinearColor WaterVec(0.f, 0.f, 0.f, 1.f);
            if (MPCInst->GetVectorParameterValue(WaterParamsName, WaterVec))
            {
                S.bWaterEnabled = (WaterVec.R > 0.5f);
                S.WaterHeightWorldZ = static_cast<double>(WaterVec.G);
            }
            else
            {
                S.bWaterEnabled = false;
                S.WaterHeightWorldZ = 0.0;
            }
        }
    }

    const bool bFirstScan = S.NextSceneScanTime < 0.0;
    if (S.ActorsToInspect.IsEmpty() && (bFirstScan || S.ElapsedTime >= S.NextSceneScanTime))
    {
        for (TActorIterator<AActor> It(World); It; ++It)
        {
            AActor* Actor = *It;
            if (IsValid(Actor) && Actor != GetOwner())
            {
                S.ActorsToInspect.Add(Actor);
            }
        }
        S.NextActorIndex = 0;
        S.NextSceneScanTime = S.ElapsedTime + 5.0;
        S.NextHiddenActors.Reset();
        S.NextHiddenImpostors.Reset();
        S.NextProxyCandidates.Reset();
        if (S.ActorsToInspect.IsEmpty())
        {
            S.CachedHiddenActors.Reset();
            S.CachedHiddenImpostorComponents.Reset();
            S.CachedProxyCandidateComponents.Reset();
        }
    }
    if (!S.ActorsToInspect.IsEmpty())
    {
        // Bound material/component inspections on the first frame as well. Capture waits
        // for the first complete exclusion list, then continues using the last published list.
        const double Deadline = FPlatformTime::Seconds() + 0.0005;
        do
        {
            if (AActor* Actor = S.ActorsToInspect[S.NextActorIndex].Get())
            {
                if (!Actor->ActorHasTag(StaticRoofTag) && ShouldHideActorFromRoofCapture(Actor))
                {
                    S.NextHiddenActors.Add(Actor);
                }
                else
                {
                    TInlineComponentArray<UPrimitiveComponent*> Prims(Actor);
                    for (UPrimitiveComponent* Prim : Prims)
                    {
                        if (ShouldHidePrimitiveFromRoofCapture(Prim))
                        {
                            S.NextHiddenImpostors.Add(Prim);
                        }
                        else if (UStaticMeshComponent* SMC = Cast<UStaticMeshComponent>(Prim))
                        {
                            if (InspectRoofCaptureNeeds(SMC).RequiresProxy())
                            {
                                S.NextProxyCandidates.Add(SMC);
                            }
                        }
                    }
                }
            }
            ++S.NextActorIndex;
        } while (S.NextActorIndex < S.ActorsToInspect.Num()
            && FPlatformTime::Seconds() < Deadline);

        if (S.NextActorIndex == S.ActorsToInspect.Num())
        {
            const bool bHiddenSetChanged = S.CachedHiddenActors != S.NextHiddenActors
                || S.CachedHiddenImpostorComponents != S.NextHiddenImpostors
                || S.CachedProxyCandidateComponents != S.NextProxyCandidates;
            Swap(S.CachedHiddenActors, S.NextHiddenActors);
            Swap(S.CachedHiddenImpostorComponents, S.NextHiddenImpostors);
            Swap(S.CachedProxyCandidateComponents, S.NextProxyCandidates);
            S.ActorsToInspect.Reset();
            S.NextHiddenActors.Reset();
            S.NextHiddenImpostors.Reset();
            S.NextProxyCandidates.Reset();
            S.NextSceneScanTime = S.ElapsedTime + 5.0;
            if (bHiddenSetChanged)
            {
                S.NextPeriodicRecaptureTime = 0.0;
                S.NextCoarseRecaptureTime = 0.0;
            }
        }
    }

    if (!S.bHasCaptured && !S.ActorsToInspect.IsEmpty()) return;
    const bool bOccluderChanged = S.bOccluderMeshDirty;
    RebuildCaptureOccluderMesh();

    bool bCapturedNearThisFrame = false;
    const double SnappedZ = FMath::FloorToDouble(Camera.Z / CaptureZSnapCm + 0.5) * CaptureZSnapCm;

    if (IsValid(Capture) && IsValid(RealtimeDepthRT))
    {
        const FVector SnappedCapture(
            FMath::FloorToDouble(Camera.X / CaptureXYSnapCm) * CaptureXYSnapCm,
            FMath::FloorToDouble(Camera.Y / CaptureXYSnapCm) * CaptureXYSnapCm,
            SnappedZ);
        const bool bNeedsWarmup = !S.bHasCaptured;
        const bool bZBandChanged = S.bHasCaptured && !FMath::IsNearlyEqual(SnappedCapture.Z, S.LastCaptureOrigin.Z, 0.5);
        const bool bMoved = !SnappedCapture.Equals(S.LastCaptureOrigin, 0.5);
        // Cap steady-state near recaptures to 10 Hz during high-speed travel so CaptureScene()
        // does not stall the game thread every frame or starve the coarse cascade.
        constexpr double MinNearRecaptureIntervalSec = 0.10;
        const bool bNearCooldownElapsed = (S.LastNearCaptureTime < 0.0)
            || ((S.ElapsedTime - S.LastNearCaptureTime) >= MinNearRecaptureIntervalSec);
        const bool bPeriodicRefresh = (S.NextPeriodicRecaptureTime < 0.0 || S.ElapsedTime >= S.NextPeriodicRecaptureTime);
        if (bNeedsWarmup || bWorldShifted || bOccluderChanged || bZBandChanged || (bMoved && bNearCooldownElapsed) || bPeriodicRefresh)
        {
            SyncRoofCaptureProxies(SnappedCapture);
            ApplyCaptureHiddenLists(Capture, World, true);
            const FVector CaptureWorldPos = SnappedCapture + FVector(0.0, 0.0, CaptureOffsetZCm);
            Capture->SetWorldLocationAndRotation(CaptureWorldPos, GetWorldDownQuat());
            Capture->CaptureScene();
            S.LastCaptureOrigin = SnappedCapture;
            S.LastNearCaptureTime = S.ElapsedTime;
            S.bHasCaptured = true;
            S.NextPeriodicRecaptureTime = S.ElapsedTime + 4.0;
            S.PendingReadbackOrigin = SnappedCapture + Shift;
            S.bNeedsReadbackAfterCapture = true;
            bCapturedNearThisFrame = true;
        }
    }

    // Coarse cascade covers the full render distance asynchronously in parallel with the near cascade.
    // After initial warmup, stagger steady-state recaptures onto frames where Near did not recapture
    // so game-thread scene gathering stays flat while GPU depth passes and readbacks overlap.
    bool bCapturedCoarseThisFrame = false;
    if (IsValid(CoarseCapture) && IsValid(CoarseDepthRT))
    {
        const float DesiredCoarseWidth = ComputeCoarseOrthoWidthCm(Radius);
        const double CoarseSnapCm = ComputeCoarseXYSnapCm(DesiredCoarseWidth);
        const FVector SnappedCoarse(
            FMath::FloorToDouble(Camera.X / CoarseSnapCm) * CoarseSnapCm,
            FMath::FloorToDouble(Camera.Y / CoarseSnapCm) * CoarseSnapCm,
            SnappedZ);
        const bool bCoarseWarmup = !S.bHasCoarseCaptured;
        const bool bCoarseWidthChanged = !FMath::IsNearlyEqual(S.LastCoarseOrthoWidthCm, DesiredCoarseWidth, 100.0f);
        // Keep Coarse Z synchronized with Near Z on the exact frame a 102.4 m Z band is crossed
        // so dual-cascade depth lookup never experiences a 1-frame 102.4 m vertical flicker.
        const bool bCoarseZChanged = S.bHasCoarseCaptured && !FMath::IsNearlyEqual(SnappedCoarse.Z, S.LastCoarseCaptureOrigin.Z, 0.5);
        const bool bCoarseMoved = !SnappedCoarse.Equals(S.LastCoarseCaptureOrigin, 0.5);
        const bool bCoarseDriftedFar = S.bHasCoarseCaptured
            && (FMath::Abs(SnappedCoarse.X - S.LastCoarseCaptureOrigin.X) >= CoarseSnapCm * 2.0
                || FMath::Abs(SnappedCoarse.Y - S.LastCoarseCaptureOrigin.Y) >= CoarseSnapCm * 2.0);
        const bool bCoarsePeriodic = (S.NextCoarseRecaptureTime < 0.0 || S.ElapsedTime >= S.NextCoarseRecaptureTime);
        const bool bCanCaptureThisFrame = !bCapturedNearThisFrame || bCoarseWarmup || bCoarseWidthChanged || bCoarseZChanged || bCoarseDriftedFar || bWorldShifted;
        if (bCanCaptureThisFrame && (bCoarseWarmup || bCoarseWidthChanged || bCoarseZChanged || bCoarseMoved || bWorldShifted || bOccluderChanged || bCoarsePeriodic))
        {
            if (bCoarseWidthChanged)
            {
                CoarseCapture->OrthoWidth = DesiredCoarseWidth;
                CoarseCapture->CustomProjectionMatrix = FReversedZOrthoMatrix(
                    DesiredCoarseWidth * 0.5, DesiredCoarseWidth * 0.5, 1.0 / CaptureDepthCm, 0.0);
                CoarseCapture->MarkRenderStateDirty();
            }
            ApplyCaptureHiddenLists(CoarseCapture, World, false);
            const FVector CoarseWorldPos = SnappedCoarse + FVector(0.0, 0.0, CaptureOffsetZCm);
            CoarseCapture->SetWorldLocationAndRotation(CoarseWorldPos, GetWorldDownQuat());
            CoarseCapture->CaptureScene();
            S.LastCoarseCaptureOrigin = SnappedCoarse;
            S.LastCoarseOrthoWidthCm = DesiredCoarseWidth;
            S.bHasCoarseCaptured = true;
            S.NextCoarseRecaptureTime = S.ElapsedTime + 10.0;
            S.PendingCoarseReadbackOrigin = SnappedCoarse + Shift;
            S.PendingCoarseReadbackWidthCm = DesiredCoarseWidth;
            S.bNeedsCoarseReadbackAfterCapture = true;
            bCapturedCoarseThisFrame = true;
        }
    }

    // Defer GPU readback to the frame after CaptureScene() so the depth capture pass is
    // guaranteed to have completed before AddEnqueueCopyPass copies the target, and GPU work stays spread out.
    if (S.bNeedsReadbackAfterCapture && !bCapturedNearThisFrame && IsValid(RealtimeDepthRT))
    {
        RequestAsyncDepthReadback(S.PendingReadbackOrigin);
    }
    if (S.bNeedsCoarseReadbackAfterCapture && !bCapturedCoarseThisFrame && IsValid(CoarseDepthRT))
    {
        RequestAsyncCoarseDepthReadback(S.PendingCoarseReadbackOrigin, S.PendingCoarseReadbackWidthCm);
    }
    PublishProjection(Camera, Radius);
}

void UWeatherSurfaceComponent::ApplyCaptureHiddenLists(
    USceneCaptureComponent2D* TargetCapture, UWorld* World, const bool bIncludeProxies) const
{
    if (!State || !IsValid(TargetCapture) || !World) return;
    const FWeatherSurfaceState& S = *State;
    TargetCapture->HiddenActors.Reset(S.CachedHiddenActors.Num() + 4);
    for (const TWeakObjectPtr<AActor>& WeakHidden : S.CachedHiddenActors)
    {
        if (AActor* HiddenActor = WeakHidden.Get(); IsValid(HiddenActor))
        {
            TargetCapture->HiddenActors.Add(HiddenActor);
        }
    }
    TargetCapture->HiddenComponents.Reset(S.CachedHiddenImpostorComponents.Num() + 4);
    for (const TWeakObjectPtr<UPrimitiveComponent>& WeakImp : S.CachedHiddenImpostorComponents)
    {
        if (UPrimitiveComponent* ImpPrim = WeakImp.Get(); IsValid(ImpPrim))
        {
            TargetCapture->HiddenComponents.Add(ImpPrim);
        }
    }
    if (AActor* OwnerActor = GetOwner())
    {
        for (UActorComponent* Comp : OwnerActor->GetComponents())
        {
            if (auto* Prim = Cast<UPrimitiveComponent>(Comp); Prim && Prim != CaptureOccluderMesh.Get())
            {
                if (!bIncludeProxies)
                {
                    TargetCapture->HiddenComponents.Add(Prim);
                }
                else
                {
                    UStaticMeshComponent* AsProxy = Cast<UStaticMeshComponent>(Prim);
                    if (!AsProxy || !RoofCaptureProxies.Contains(AsProxy))
                    {
                        TargetCapture->HiddenComponents.Add(Prim);
                    }
                }
            }
        }
    }
    if (const auto* PC = World->GetFirstPlayerController(); IsValid(PC))
    {
        if (APawn* CameraPawn = PC->GetPawn(); IsValid(CameraPawn))
        {
            TargetCapture->HiddenActors.Add(CameraPawn);
            TArray<AActor*> AttachedActors;
            CameraPawn->GetAttachedActors(AttachedActors, false, true);
            for (AActor* Attached : AttachedActors)
            {
                if (IsValid(Attached)) TargetCapture->HiddenActors.Add(Attached);
            }
        }
    }
}

void UWeatherSurfaceComponent::RefreshParticleBindings()
{
    PublishParticleMaterial(true);
}

void UWeatherSurfaceComponent::PublishParticleMaterial(const bool bForceRebind)
{
    if (!State) return;
    FWeatherSurfaceState& S = *State;
    if (!IsValid(RealtimeDepthRT) || !S.bHasCaptured) return;

    UNiagaraComponent* TargetComp = (IsValid(Particles) && IsValid(Particles->GetAsset())) ? Particles.Get() : nullptr;
    if (!TargetComp)
    {
        if (AActor* OwnerActor = GetOwner())
        {
            TInlineComponentArray<UNiagaraComponent*, 4> OwnerNiagara;
            OwnerActor->GetComponents<UNiagaraComponent>(OwnerNiagara);
            for (UNiagaraComponent* Comp : OwnerNiagara)
            {
                if (IsValid(Comp) && IsValid(Comp->GetAsset()))
                {
                    TargetComp = Comp;
                    break;
                }
            }
        }
    }
    if (!TargetComp) return;

    UNiagaraSystem* SystemAsset = TargetComp->GetAsset();
    if (!IsValid(SystemAsset)) return;

    static const FName ParticleMatParamName(TEXT("User.WeatherParticleMaterial"));
    const bool bSystemChanged = (S.LastPublishedParticleSystem.Get() != SystemAsset);

    if (!IsValid(ParticleMID) || bSystemChanged)
    {
        UMaterialInterface* BaseParticleMat = nullptr;
        const FNiagaraVariable MatVar(
            FNiagaraTypeDefinition(UMaterialInterface::StaticClass()),
            ParticleMatParamName);
        if (UObject* ExposedObj = SystemAsset->GetExposedParameters().GetUObject(MatVar))
        {
            BaseParticleMat = Cast<UMaterialInterface>(ExposedObj);
        }
        if (!IsValid(BaseParticleMat))
        {
            for (const FNiagaraEmitterHandle& Handle : SystemAsset->GetEmitterHandles())
            {
                if (const FVersionedNiagaraEmitterData* EmitterData = Handle.GetEmitterData())
                {
                    for (const UNiagaraRendererProperties* Renderer : EmitterData->GetRenderers())
                    {
                        if (const UNiagaraSpriteRendererProperties* SpriteRenderer = Cast<UNiagaraSpriteRendererProperties>(Renderer))
                        {
                            if (SpriteRenderer->MaterialUserParamBinding.Parameter.GetName() == ParticleMatParamName
                                && IsValid(SpriteRenderer->Material))
                            {
                                BaseParticleMat = SpriteRenderer->Material;
                                break;
                            }
                        }
                    }
                }
                if (IsValid(BaseParticleMat)) break;
            }
        }
        S.LastPublishedParticleSystem = SystemAsset;
        if (IsValid(BaseParticleMat))
        {
            if (!IsValid(ParticleMID) || ParticleMIDParent != BaseParticleMat)
            {
                ParticleMID = UMaterialInstanceDynamic::Create(BaseParticleMat, this);
                ParticleMIDParent = BaseParticleMat;
                S.LastPublishedParticleRT.Reset();
            }
        }
    }

    if (!IsValid(ParticleMID)) return;

    // Global weather capture & ocean/snow parameters are published once via MPC_ShaderLibrary.
    // ParticleMID only carries the per-world R16F roof depth render target texture.
    const bool bRTChanged = bForceRebind || (S.LastPublishedParticleRT.Get() != RealtimeDepthRT.Get());
    if (bRTChanged)
    {
        ParticleMID->SetTextureParameterValue(RoofName, RealtimeDepthRT.Get());
        S.LastPublishedParticleRT = RealtimeDepthRT.Get();
    }
    if (bForceRebind || bSystemChanged || bRTChanged)
    {
        TargetComp->SetVariableMaterial(ParticleMatParamName, ParticleMID.Get());
    }
}

void UWeatherSurfaceComponent::PublishProjection(const FVector& Camera, float RenderRadius)
{
    if (!State) return;
    FWeatherSurfaceState& S = *State;
    const bool bDepthReady = IsValid(RealtimeDepthRT) && S.bHasCaptured && S.CaptureWarmupFrames >= 2;

    // Publish roof depth RT and capture parameters to the weather particle MID BEFORE any
    // Decal/SurfaceMID early return so material-based ceiling masking stays active on frame 0.
    if (bDepthReady)
    {
        PublishParticleMaterial(false);
    }

    const bool bShouldShow = bDepthReady && FMath::IsFinite(S.Open.Water) && FMath::IsFinite(S.Open.Snow) && (S.Open.Water > 0.03f || S.Open.Snow > 0.03f);
    const float ActiveRainIntensity = (bDepthReady && S.SmoothedRippleRain > 0.001f) ? S.SmoothedRippleRain : 0.f;

    float SurfaceEffectEnabledVal = 1.f;
    float RainRipplesEnabledVal = 1.f;
    if (!IsValid(ShaderLibraryMPC))
    {
        static constexpr TCHAR DefaultMPCPath[] = TEXT("/ShaderLibrary/MPC_ShaderLibrary.MPC_ShaderLibrary");
        ShaderLibraryMPC = LoadObject<UMaterialParameterCollection>(nullptr, DefaultMPCPath);
    }
    if (IsValid(ShaderLibraryMPC))
    {
        if (UWorld* World = GetWorld())
        {
            if (UMaterialParameterCollectionInstance* MPCInst = World->GetParameterCollectionInstance(ShaderLibraryMPC))
            {
                static const FName FeatureFlagsName(TEXT("WeatherFeatureFlags"));
                FLinearColor FlagsVec(1.f, 1.f, 0.f, 0.f);
                if (MPCInst->GetVectorParameterValue(FeatureFlagsName, FlagsVec))
                {
                    SurfaceEffectEnabledVal = FlagsVec.R;
                    RainRipplesEnabledVal = FlagsVec.G;
                }
                const bool bAllowSurface = (SurfaceEffectEnabledVal > 0.5f);
                const bool bAllowRipples = bAllowSurface && (RainRipplesEnabledVal > 0.001f);
                const bool bShowSurface = bShouldShow && bAllowSurface;
                const float EffectiveRippleRain = (bAllowRipples && ActiveRainIntensity > 0.001f) ? ActiveRainIntensity : 0.0f;
                // Drive IsSnow from actual accumulated surface snow share so snow decals never
                // snap to rain/dark appearance the instant snowfall stops while snow is still melting.
                const float StockSum = S.Open.Water + S.Open.Snow;
                const float IsSnowVal = (StockSum > 1.e-4f)
                    ? FMath::Clamp(S.Open.Snow / StockSum, 0.0f, 1.0f)
                    : ((S.WeatherKind == EWeatherKind::Snow) ? 1.0f : 0.0f);
                const FLinearColor SurfaceParams(
                    bShowSurface ? 1.0f : 0.0f,
                    bShowSurface ? S.Open.Water : 0.0f,
                    bShowSurface ? S.Open.Snow : 0.0f,
                    EffectiveRippleRain);

                const bool bSurfaceDirty = !S.bHasPublishedMPC
                    || !SurfaceParams.Equals(S.LastPublishedSurfaceParams, 1.e-4f)
                    || !FMath::IsNearlyEqual(IsSnowVal, S.LastPublishedIsSnow, 1.e-4f);
                if (bSurfaceDirty)
                {
                    WriteWeatherSurfaceMPC(MPCInst, SurfaceParams, IsSnowVal, EffectiveRippleRain <= 0.001f);
                    S.LastPublishedSurfaceParams = SurfaceParams;
                    S.LastPublishedIsSnow = IsSnowVal;
                }

                // Publish roof-depth capture bounds to MPC while weather surface or rain ripples are active,
                // unless WorldEnvManager is actively driving water wake pulses (CaptureOrigin.A < -9999).
                if (bDepthReady && (bShowSurface || EffectiveRippleRain > 0.001f))
                {
                    static const FName CaptureOriginName(TEXT("WeatherCaptureOrigin"));
                    static const FName CaptureParamsName(TEXT("WeatherCaptureParams"));
                    FLinearColor CurrentOriginMPC = FLinearColor::Transparent;
                    const bool bWaterWakeActive =
                        MPCInst->GetVectorParameterValue(CaptureOriginName, CurrentOriginMPC)
                        && CurrentOriginMPC.A < -9999.0f;
                    if (!bWaterWakeActive)
                    {
                        const FLinearColor CaptureOriginVec(
                            static_cast<float>(S.LastCaptureOrigin.X),
                            static_cast<float>(S.LastCaptureOrigin.Y),
                            static_cast<float>(S.LastCaptureOrigin.Z),
                            OrthoWidthCm);
                        const FLinearColor CaptureParamsVec(
                            static_cast<float>(CaptureDepthCm),
                            static_cast<float>(CaptureOffsetZCm),
                            UniformCeilingBiasCm,
                            static_cast<float>(RealtimeDepthRT->SizeX > 0 ? RealtimeDepthRT->SizeX : DepthRes));
                        if (!S.bHasPublishedCaptureMPC || !CaptureOriginVec.Equals(S.LastPublishedCaptureOrigin, 0.5f))
                        {
                            MPCInst->SetVectorParameterValue(CaptureOriginName, CaptureOriginVec);
                            S.LastPublishedCaptureOrigin = CaptureOriginVec;
                        }
                        if (!S.bHasPublishedCaptureMPC || !CaptureParamsVec.Equals(S.LastPublishedCaptureParams, 1.e-3f))
                        {
                            MPCInst->SetVectorParameterValue(CaptureParamsName, CaptureParamsVec);
                            S.LastPublishedCaptureParams = CaptureParamsVec;
                        }
                        S.bHasPublishedCaptureMPC = true;
                    }
                    else
                    {
                        S.bHasPublishedCaptureMPC = false;
                    }
                }
                S.bHasPublishedMPC = true;
            }
        }
    }
    const bool bSurfaceEffectAllowed = (SurfaceEffectEnabledVal > 0.5f);
    const bool bEffectiveShouldShow = bShouldShow && bSurfaceEffectAllowed;
    const float EffectiveRippleIntensity = (bEffectiveShouldShow && RainRipplesEnabledVal > 0.001f) ? ActiveRainIntensity : 0.0f;

    if (!IsValid(SurfaceMID) || !IsValid(Decal)) return;

    // Never unhide the full-world decal while its shader map is still compiling: UE5 otherwise
    // substitutes the opaque dark DefaultDeferredDecalMaterial across the entire RenderRadius.
    bool bShaderMapReady = true;
    if (const FMaterialResource* DecalMatRes = SurfaceMID->GetMaterialResource(GMaxRHIShaderPlatform))
    {
        bShaderMapReady = DecalMatRes->IsGameThreadShaderMapComplete();
    }
    if (!bEffectiveShouldShow || !bShaderMapReady)
    {
        if (S.bHasPublishedSurfaceMID)
        {
            static const FName WeatherStocksZeroName(TEXT("WeatherStocks"));
            static const FName CombinedGridZeroName(TEXT("WeatherCombinedGrid"));
            const FLinearColor ZeroStocks(0.f, 0.f, 1.f, 0.f);
            const FLinearColor ZeroCombined(-1.f, 0.f, 0.f, 0.f);
            if (!S.LastSurfaceWeatherStocks.Equals(ZeroStocks, 1.0e-4f))
            {
                SurfaceMID->SetVectorParameterValue(WeatherStocksZeroName, ZeroStocks);
                S.LastSurfaceWeatherStocks = ZeroStocks;
            }
            if (!S.LastSurfaceCombinedGrid.Equals(ZeroCombined, 1.0e-4f))
            {
                SurfaceMID->SetVectorParameterValue(CombinedGridZeroName, ZeroCombined);
                S.LastSurfaceCombinedGrid = ZeroCombined;
            }
        }
        if (Decal->IsVisible() || !Decal->bHiddenInGame)
        {
            Decal->SetVisibility(false);
            Decal->SetHiddenInGame(true);
        }
        return;
    }

    if (!S.bHasPublishedSurfaceMID)
    {
        SurfaceMID->SetTextureParameterValue(RoofName, RealtimeDepthRT);
        SurfaceMID->SetTextureParameterValue(StocksName, IsValid(CoarseDepthRT) ? CoarseDepthRT.Get() : RealtimeDepthRT.Get());
    }

    const FVector High(
        FMath::FloorToDouble(Camera.X / PeriodCm) * PeriodCm,
        FMath::FloorToDouble(Camera.Y / PeriodCm) * PeriodCm,
        FMath::FloorToDouble(Camera.Z / PeriodCm) * PeriodCm);

    const double WaterEnabledFlag = S.bWaterEnabled ? 1.0 : 0.0;
    const double WaterLocalZ = S.bWaterEnabled ? S.WaterHeightWorldZ - High.Z : -1.e9;

    static const FName WorldOriginName(TEXT("WeatherWorldOrigin"));
    static const FName ObserverName(TEXT("WeatherObserver"));
    static const FName WeatherStocksName(TEXT("WeatherStocks"));
    static const FName PatternOffsetName(TEXT("WeatherPatternOffset"));
    static const FName GridName(TEXT("WeatherGrid"));
    static const FName HistoryGridName(TEXT("WeatherHistoryGrid"));
    static const FName CombinedGridName(TEXT("WeatherCombinedGrid"));
    const float SafeWater = FMath::IsFinite(S.Open.Water) ? FMath::Clamp(S.Open.Water, 0.f, 1.f) : 0.f;
    const float SafeSnow = FMath::IsFinite(S.Open.Snow) ? FMath::Clamp(S.Open.Snow, 0.f, 1.f) : 0.f;
    const float SafeRadius = FMath::IsFinite(RenderRadius) ? FMath::Max(RenderRadius, 1.f) : 1.f;
    float PublishedCoarseWidth = 0.f;
    float PackedCoarseDelta = -1.f;
    if (S.bHasCoarseCaptured && IsValid(CoarseDepthRT) && S.LastCoarseOrthoWidthCm > OrthoWidthCm + 1.f)
    {
        const int64 DeltaSnapX = FMath::RoundToInt64((S.LastCoarseCaptureOrigin.X - S.LastCaptureOrigin.X) / CaptureXYSnapCm);
        const int64 DeltaSnapY = FMath::RoundToInt64((S.LastCoarseCaptureOrigin.Y - S.LastCaptureOrigin.Y) / CaptureXYSnapCm);
        constexpr int64 PackBias = static_cast<int64>(SL_ROOF_COARSE_DELTA_PACK_BIAS);
        constexpr int64 PackStride = static_cast<int64>(SL_ROOF_COARSE_DELTA_PACK_STRIDE);
        if (FMath::Abs(DeltaSnapX) < PackBias && FMath::Abs(DeltaSnapY) < PackBias)
        {
            PublishedCoarseWidth = S.LastCoarseOrthoWidthCm;
            PackedCoarseDelta = static_cast<float>((DeltaSnapX + PackBias) * PackStride + (DeltaSnapY + PackBias));
        }
    }

    const FLinearColor WorldOriginVec = ToLinearVec(High);
    const FLinearColor ObserverVec = ToLinearVec(Camera - High);
    const FLinearColor WeatherStocksVec(SafeWater, SafeSnow, SafeRadius, 0.f);
    const FLinearColor PatternOffsetVec = ToLinearVec(FVector(WaterEnabledFlag, WaterLocalZ, FMath::Fmod(S.ElapsedTime, 1024.)));
    const FLinearColor GridVec = ToLinearVec(S.LastCaptureOrigin - High);
    const FLinearColor HistoryGridVec(static_cast<float>(CaptureDepthCm), static_cast<float>(CaptureOffsetZCm), PublishedCoarseWidth, 0.f);
    const FLinearColor CombinedGridVec(PackedCoarseDelta, EffectiveRippleIntensity, -2.f, 0.f);

    auto UpdateMidParamIfChanged = [&](const FName& ParamName, FLinearColor& Cached, const FLinearColor& Next, const float Tol)
    {
        if (!S.bHasPublishedSurfaceMID || !Cached.Equals(Next, Tol))
        {
            SurfaceMID->SetVectorParameterValue(ParamName, Next);
            Cached = Next;
        }
    };
    UpdateMidParamIfChanged(WorldOriginName, S.LastSurfaceWorldOrigin, WorldOriginVec, 1.0e-3f);
    UpdateMidParamIfChanged(ObserverName, S.LastSurfaceObserver, ObserverVec, 1.0e-2f);
    UpdateMidParamIfChanged(WeatherStocksName, S.LastSurfaceWeatherStocks, WeatherStocksVec, 1.0e-4f);
    UpdateMidParamIfChanged(PatternOffsetName, S.LastSurfacePatternOffset, PatternOffsetVec, 1.0e-3f);
    UpdateMidParamIfChanged(GridName, S.LastSurfaceGrid, GridVec, 1.0e-2f);
    UpdateMidParamIfChanged(HistoryGridName, S.LastSurfaceHistoryGrid, HistoryGridVec, 1.0e-3f);
    UpdateMidParamIfChanged(CombinedGridName, S.LastSurfaceCombinedGrid, CombinedGridVec, 1.0e-4f);
    S.bHasPublishedSurfaceMID = true;

    if (!Decal->DecalSize.Equals(FVector(RenderRadius)))
    {
        Decal->DecalSize = FVector(RenderRadius);
        Decal->MarkRenderStateDirty();
    }
    const FQuat DownQuat = GetWorldDownQuat();
    const double DecalRepositionThresholdCm = FMath::Clamp(static_cast<double>(SafeRadius) * 0.25, 2500.0, 25000.0);
    if (!Decal->IsVisible()
        || FVector::DistSquared(Camera, Decal->GetComponentLocation()) > DecalRepositionThresholdCm * DecalRepositionThresholdCm
        || !Decal->GetComponentQuat().Equals(DownQuat, 1.0e-4f)
        || !Decal->GetComponentScale().Equals(FVector::OneVector, 1.0e-4f))
    {
        Decal->SetWorldScale3D(FVector::OneVector);
        Decal->SetWorldLocationAndRotation(Camera, DownQuat);
    }

    if (Decal->bHiddenInGame)
    {
        Decal->SetHiddenInGame(false);
    }
    if (!Decal->IsVisible())
    {
        Decal->SetVisibility(true);
    }
}
