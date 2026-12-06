#pragma once
#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "WeatherRuntimeActor.generated.h"
class UMaterialInterface;
class UMaterialParameterCollection;
class UNiagaraComponent;
class USceneCaptureComponent2D;
class UDecalComponent;
class UWeatherSurfaceComponent;
struct FWeatherWaterBox;
class UWeatherPrecipitationComponent;
class UTextureRenderTarget2D;
UCLASS(BlueprintType)
class SHADERLIBRARY_API AWeatherRuntimeActor : public AActor
{
    GENERATED_BODY()
public:
    AWeatherRuntimeActor();
    UFUNCTION(BlueprintCallable, Category="Weather")
    void ConfigureWeather(const FString& InPreset, float InIntensity, USceneComponent* InCamera);
    UFUNCTION(BlueprintCallable, Category="Weather")
    void SetWeatherCamera(USceneComponent* InCamera);
    UFUNCTION(BlueprintPure, Category="Weather")
    float GetSurfaceCoverage() const;
    void SetSurfaceMaterial(UMaterialInterface* Material);
    void SetShaderLibraryMPC(UMaterialParameterCollection* InMPC);
    void SetRenderRadius(float Cm);
    void SetPrecipitationHeightLimit(bool bInLimitHeight, double InMaxHeightCm);
    void SetWaterBounds(const TArray<FWeatherWaterBox>& InBounds);
    bool HasSurfaceDeposits() const;
    bool IsPrecipitationVisible() const { return VisualIntensity > 0.001f; }
    UTextureRenderTarget2D* GetRoofDepthRenderTarget() const;
protected:
    virtual void PostInitializeComponents() override;
    virtual void BeginPlay() override;
    virtual void Tick(float DeltaSeconds) override;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Weather|Capture")
    TObjectPtr<USceneCaptureComponent2D> SceneCapture;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Weather|Capture")
    TObjectPtr<USceneCaptureComponent2D> CoarseSceneCapture;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Weather|Niagara")
    TObjectPtr<UNiagaraComponent> Niagara;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Weather|Surface")
    TObjectPtr<UDecalComponent> SurfaceDecal;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Weather|Surface")
    TObjectPtr<UWeatherSurfaceComponent> Surface;
    /** Height of the overhead precipitation source above the observer. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Weather|Capture", meta=(Units="cm"))
    float CaptureHeightOffset = 1500.f;
    /** Horizontal particle radius; the surface decal still follows the world's full render distance. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Weather|Particles", meta=(ClampMin="30",ClampMax="500",Units="m"))
    float PrecipitationRadiusMeters = 160.f;
    /** Half-extents (cm) of the world-space toroidal wrap box around the observer for Niagara particles. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Weather|Niagara", meta=(Units="cm"))
    FVector WeatherBoxExtent = FVector(1800.0, 1800.0, 1200.0);
    // Keep the existing Blueprint tuning properties. The units are normalized surface
    // stock per second; the new defaults leave a visible meltwater and drying interval.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Weather|Surface", meta=(ClampMin="0.0"))
    float WetnessRiseRate = 0.11f;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Weather|Surface", meta=(ClampMin="0.0"))
    float WetnessDryRate = 0.036f;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Weather|Surface", meta=(ClampMin="0.0"))
    float SnowAccumulationRate = 0.020f;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Weather|Surface", meta=(ClampMin="0.0"))
    float SnowMeltRate = 1.0f / 42.0f;

private:
    void ApplyCustomRainSettings();
    void PushNiagaraWeatherParams(float EffectiveIntensity, bool bForce = false);
    void PushNiagaraBoxBounds(const FVector& BoxCenter, const FVector& BoxExtent, bool bForce = false);
    UPROPERTY() TObjectPtr<UWeatherPrecipitationComponent> Precipitation;
    float RenderRadiusCm=819200.f;
    TWeakObjectPtr<USceneComponent> WeatherCamera;
    FVector LastObserver = FVector::ZeroVector;
    bool bHasObserver = false;
    bool bSnow = false;
    bool bUseCustomRain = false;
    bool bRetireWhenDry = false;
    bool bLimitPrecipitationHeight = false;
    double MaxPrecipitationHeightCm = 100000.0;
    float Intensity = 0.f;
    float VisualIntensity = 0.f;
    float LastPublishedNiagaraIntensity = -1.f;
    bool bLastPublishedNiagaraSnow = false;
    bool bHasPublishedNiagaraWeatherParams = false;
    FVector LastPublishedBoxCenter = FVector::ZeroVector;
    FVector LastPublishedBoxExtent = FVector::ZeroVector;
    bool bHasPublishedBoxBounds = false;
};
