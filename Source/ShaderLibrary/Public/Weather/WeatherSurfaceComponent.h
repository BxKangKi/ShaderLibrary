// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once
#include "CoreMinimal.h"
#include "Containers/ArrayView.h"
#include "Components/ActorComponent.h"
#include "Math/Float16.h"
#include "WeatherSurfaceComponent.generated.h"

class UDecalComponent;
class UMaterialInstanceDynamic;
class UMaterialInterface;
class UMaterialParameterCollection;
class UNiagaraComponent;
class UProceduralMeshComponent;
class USceneCaptureComponent2D;
class UStaticMeshComponent;
class UTextureRenderTarget2D;
struct FWeatherSurfaceState;

struct FWeatherWaterBox
{
    FTransform LocalToWorld = FTransform::Identity;
    FVector HalfExtent = FVector::ZeroVector;
    double TopZ = 0.0;

    bool Equals(const FWeatherWaterBox& Other, double Tol = 1.0) const
    {
        return LocalToWorld.GetLocation().Equals(Other.LocalToWorld.GetLocation(), Tol)
            && LocalToWorld.GetScale3D().Equals(Other.LocalToWorld.GetScale3D(), 1.e-5)
            && HalfExtent.Equals(Other.HalfExtent, Tol)
            && FMath::IsNearlyEqual(TopZ, Other.TopZ, Tol)
            && LocalToWorld.GetRotation().Equals(Other.LocalToWorld.GetRotation(), 1.e-3);
    }
};

// Borrowed on the game thread for the duration of one joined precipitation update.
// The views refer to CPU buffers owned and replaced exclusively by the game thread.
struct SHADERLIBRARY_API FWeatherOcclusionView
{
    TConstArrayView<FWeatherWaterBox> WaterBoxes;
    TConstArrayView<FFloat16> RoofDepth;
    FVector CaptureOrigin = FVector::ZeroVector;
    double WaterHeight = 0.;
    int32 Width = 0, Height = 0;
    bool bWaterEnabled = false;

    // Optional coarse cascade covering the full render distance outside the near detailed window.
    TConstArrayView<FFloat16> CoarseRoofDepth;
    FVector CoarseCaptureOrigin = FVector::ZeroVector;
    int32 CoarseWidth = 0, CoarseHeight = 0;
    float CoarseOrthoWidthCm = 0.f;

    bool IsUnderwater(const FVector& WorldPos) const;
    bool BlocksPrecipitation(const FVector& WorldPos) const;
};

/**
 * Dual-cascade downward orthographic highest-blocker capture (near detailed + coarse full render
 * distance) and weather surface decal controller.
 * Stores positive linear centimetres in R16F and runs parallel asynchronous GPU readbacks.
 */
UCLASS()
class SHADERLIBRARY_API UWeatherSurfaceComponent : public UActorComponent
{
    GENERATED_BODY()
public:
    UWeatherSurfaceComponent();
    virtual ~UWeatherSurfaceComponent();
    void Bind(USceneCaptureComponent2D* InCapture, UNiagaraComponent* InParticles, UDecalComponent* InDecal);
    void BindCoarseCapture(USceneCaptureComponent2D* InCoarseCapture);
    void SetMaterial(UMaterialInterface* Parent);
    void SetShaderLibraryMPC(UMaterialParameterCollection* InMPC);
    void SetOccluderMaterials(UMaterialInterface* InOpaque, UMaterialInterface* InTwoSided = nullptr);
    void SetRadius(float Cm);
    void SetRates(float Wet, float Dry, float Accumulate, float Melt);
    void SetPrecipitation(bool Snow, float Intensity);
    void SetWaterBounds(const TArray<FWeatherWaterBox>& InBounds);
    void Update(const FVector& Camera, const FVector& Forward, float DeltaSeconds);
    void RefreshParticleBindings();
    bool HasDeposits() const;
    bool HasRainImage() const;
    UTextureRenderTarget2D* GetRoofDepthRenderTarget() const;
    FWeatherOcclusionView GetOcclusionView() const;
    float GetCoverage() const;
    virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

private:
    UPROPERTY(Transient) TObjectPtr<USceneCaptureComponent2D> Capture;
    UPROPERTY(Transient) TObjectPtr<USceneCaptureComponent2D> CoarseCapture;
    UPROPERTY(Transient) TObjectPtr<UNiagaraComponent> Particles;
    UPROPERTY(Transient) TObjectPtr<UDecalComponent> Decal;
    UPROPERTY(Transient) TObjectPtr<UMaterialInterface> SurfaceParent;
    UPROPERTY(EditAnywhere, Category="Weather") TObjectPtr<UMaterialInterface> DefaultDecalMaterial;
    UPROPERTY(Transient) TObjectPtr<UMaterialInterface> AuthoredDecalMaterial;
    UPROPERTY(EditAnywhere, Category="Weather") TObjectPtr<UMaterialInterface> OpaqueOccluderMaterial;
    UPROPERTY(EditAnywhere, Category="Weather") TObjectPtr<UMaterialInterface> TwoSidedOccluderMaterial;
    UPROPERTY(Transient) TObjectPtr<UMaterialInstanceDynamic> SurfaceMID;
    UPROPERTY(Transient) TObjectPtr<UMaterialInstanceDynamic> ParticleMID;
    UPROPERTY(Transient) TObjectPtr<UMaterialInterface> ParticleMIDParent;
    UPROPERTY(Transient) TObjectPtr<UTextureRenderTarget2D> RealtimeDepthRT;
    UPROPERTY(Transient) TObjectPtr<UTextureRenderTarget2D> CoarseDepthRT;
    UPROPERTY(Transient) TObjectPtr<UProceduralMeshComponent> CaptureOccluderMesh;
    UPROPERTY(Transient) TArray<TObjectPtr<UStaticMeshComponent>> RoofCaptureProxies;
    UPROPERTY(EditAnywhere, Category="Weather") TObjectPtr<UMaterialParameterCollection> ShaderLibraryMPC;
    TSharedPtr<FWeatherSurfaceState> State;
    float Radius = 819200.f;

    void InitializeMaterialParameters();
    void EnsureRealtimeDepthCapture();
    void EnsureCoarseDepthCapture();
    void RebuildCaptureOccluderMesh();
    UMaterialInterface* ResolveTwoSidedOccluderMaterial();
    void SyncRoofCaptureProxies(const FVector& SnappedCapture);
    void ClearRoofCaptureProxies();
    void ApplyCaptureHiddenLists(USceneCaptureComponent2D* TargetCapture, UWorld* World, bool bIncludeProxies) const;
    void PollAsyncDepthReadback();
    void RequestAsyncDepthReadback(const FVector& CaptureOrigin);
    void RequestAsyncCoarseDepthReadback(const FVector& CaptureOrigin, float CoarseOrthoWidthCm);
    void PublishParticleMaterial(bool bForceRebind);
    void PublishProjection(const FVector& Camera, float RenderRadius);
    void ReleaseMaps();
};
