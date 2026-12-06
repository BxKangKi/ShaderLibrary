#include "Weather/WeatherRuntimeActor.h"
#include "Weather/WeatherSurfaceComponent.h"
#include "WeatherCaptureConstants.ush"
#include "WeatherPrecipitationComponent.h"
#include "PrecipitationField.h"
#include "Components/DecalComponent.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Engine/World.h"
#include "NiagaraComponent.h"
#include "NiagaraSystem.h"
#include "GameFramework/PlayerController.h"
#include "Camera/PlayerCameraManager.h"

AWeatherRuntimeActor::AWeatherRuntimeActor()
{
    PrimaryActorTick.bCanEverTick=true;
    PrimaryActorTick.TickGroup=TG_PostUpdateWork;
    auto* Origin=CreateDefaultSubobject<USceneComponent>(TEXT("WeatherOrigin"));
    SetRootComponent(Origin);
    auto InitCapture = [Origin](USceneCaptureComponent2D* Cap, float InitialOrthoWidth)
    {
        Cap->SetupAttachment(Origin);
        Cap->SetAbsolute(true, true, true);
        Cap->ProjectionType = ECameraProjectionMode::Orthographic;
        Cap->OrthoWidth = InitialOrthoWidth;
        Cap->bAutoCalculateOrthoPlanes = false;
        Cap->bUpdateOrthoPlanes = false;
        Cap->CaptureSource = SCS_SceneDepth;
        Cap->bRenderInMainRenderer = false;
        Cap->DetailMode = DM_Low;
        Cap->bCaptureEveryFrame = false;
        Cap->bCaptureOnMovement = false;
        Cap->bAutoActivate = false;
    };
    SceneCapture=CreateDefaultSubobject<USceneCaptureComponent2D>(TEXT("RainCapture"));
    InitCapture(SceneCapture, SL_ROOF_WIDTH_CM);
    CoarseSceneCapture=CreateDefaultSubobject<USceneCaptureComponent2D>(TEXT("RainCoarseCapture"));
    InitCapture(CoarseSceneCapture, SL_ROOF_WIDTH_CM * 2.0f);
    Niagara=CreateDefaultSubobject<UNiagaraComponent>(TEXT("RainNiagara"));
    Niagara->SetupAttachment(Origin); Niagara->SetAbsolute(true,false,false); Niagara->SetRelativeRotation(FRotator(-90,0,0)); Niagara->bAutoActivate=false;
    SurfaceDecal=CreateDefaultSubobject<UDecalComponent>(TEXT("WeatherSurfaceDecal"));
    SurfaceDecal->SetupAttachment(Origin); SurfaceDecal->SetAbsolute(true,true,true);
    SurfaceDecal->SetRelativeRotation(FRotator(-90,0,0)); SurfaceDecal->SetFadeScreenSize(0.f);
    SurfaceDecal->SortOrder = -10;
    SurfaceDecal->SetVisibility(false); SurfaceDecal->SetHiddenInGame(true);
    Surface=CreateDefaultSubobject<UWeatherSurfaceComponent>(TEXT("SurfaceWeather"));
    Precipitation=CreateDefaultSubobject<UWeatherPrecipitationComponent>(TEXT("PrecipitationSprites"));
    Precipitation->SetupAttachment(Origin);
    Precipitation->SetAbsolute(true,true,true);
}
void AWeatherRuntimeActor::PostInitializeComponents()
{
    Super::PostInitializeComponents();
    if (IsValid(SurfaceDecal))
    {
        SurfaceDecal->SetVisibility(false);
        SurfaceDecal->SetHiddenInGame(true);
    }
}
void AWeatherRuntimeActor::BeginPlay()
{
    Super::BeginPlay();
    if (IsValid(SurfaceDecal))
    {
        SurfaceDecal->SetVisibility(false);
        SurfaceDecal->SetHiddenInGame(true);
    }
    if (IsValid(Niagara))
    {
        const UNiagaraSystem* Asset = Niagara->GetAsset();
        bUseCustomRain = IsValid(Asset);
        Niagara->DeactivateImmediate();
        Niagara->SetVisibility(false);
        if (!bUseCustomRain) Niagara->SetComponentTickEnabled(false);
    }
    if (IsValid(Surface))
    {
        Surface->Bind(SceneCapture, bUseCustomRain ? Niagara.Get() : nullptr, SurfaceDecal);
        Surface->BindCoarseCapture(CoarseSceneCapture);
        Surface->SetPrecipitation(bSnow, Intensity);
    }
    ApplyCustomRainSettings();
}

void AWeatherRuntimeActor::PushNiagaraWeatherParams(const float EffectiveIntensity, const bool bForce)
{
    if (!bUseCustomRain || !IsValid(Niagara)) return;
    const float Clamped = FMath::IsFinite(EffectiveIntensity) ? FMath::Max(0.f, EffectiveIntensity) : 0.f;
    if (!bForce
        && bHasPublishedNiagaraWeatherParams
        && bLastPublishedNiagaraSnow == bSnow
        && FMath::IsNearlyEqual(LastPublishedNiagaraIntensity, Clamped, 0.001f))
    {
        return;
    }
    static const FName RainIntensityName(TEXT("RainIntensity"));
    static const FName SnowIntensityName(TEXT("SnowIntensity"));
    static const FName WeatherIntensityName(TEXT("WeatherIntensity"));
    static const FName FallSpeedScaleName(TEXT("WeatherFallSpeedScale"));
    static const FName GravityName(TEXT("WeatherGravity"));
    static const FName DragName(TEXT("WeatherDrag"));
    static const FName VelocityStretchName(TEXT("WeatherVelocityStretch"));

    Niagara->SetVariableFloat(RainIntensityName, !bSnow ? Clamped : 0.f);
    Niagara->SetVariableFloat(SnowIntensityName, bSnow ? Clamped : 0.f);
    Niagara->SetVariableFloat(WeatherIntensityName, Clamped);
    Niagara->SetVariableFloat(FallSpeedScaleName, bSnow ? 0.18f : 1.0f);
    Niagara->SetVariableVec3(GravityName, bSnow ? FVector(0.0, 0.0, -90.0) : FVector(0.0, 0.0, -1400.0));
    Niagara->SetVariableFloat(DragName, bSnow ? 4.5f : 0.15f);
    Niagara->SetVariableVec2(VelocityStretchName, bSnow ? FVector2D(1.0, 1.0) : FVector2D(1.0, 14.0));
    LastPublishedNiagaraIntensity = Clamped;
    bLastPublishedNiagaraSnow = bSnow;
    bHasPublishedNiagaraWeatherParams = true;
}

void AWeatherRuntimeActor::PushNiagaraBoxBounds(const FVector& BoxCenter, const FVector& BoxExtent, const bool bForce)
{
    if (!bUseCustomRain || !IsValid(Niagara)) return;
    static const FName BoxCenterName(TEXT("WeatherBoxCenter"));
    static const FName BoxExtentName(TEXT("WeatherBoxExtent"));
    if (bForce || !bHasPublishedBoxBounds || FVector::DistSquared(BoxCenter, LastPublishedBoxCenter) > 1.0)
    {
        // Push both Position (UE5 LWC Position User Param) and Vec3 (Vector User Param) so either type updates.
        Niagara->SetVariablePosition(BoxCenterName, BoxCenter);
        Niagara->SetVariableVec3(BoxCenterName, BoxCenter);
        LastPublishedBoxCenter = BoxCenter;
    }
    if (bForce || !bHasPublishedBoxBounds || !BoxExtent.Equals(LastPublishedBoxExtent, 0.5))
    {
        Niagara->SetVariableVec3(BoxExtentName, BoxExtent);
        LastPublishedBoxExtent = BoxExtent;
    }
    bHasPublishedBoxBounds = true;
}

void AWeatherRuntimeActor::ApplyCustomRainSettings()
{
    if (!bUseCustomRain || !IsValid(Niagara)) return;
    const float EffectiveLevel = (Intensity > 0.f) ? Intensity : VisualIntensity;
    if (EffectiveLevel > 0.001f)
    {
        // Let Tick() fade VisualIntensity smoothly instead of popping Niagara off on frame 0.
        PushNiagaraWeatherParams(VisualIntensity > 0.001f ? VisualIntensity : Intensity);
        return;
    }
    PushNiagaraWeatherParams(0.f);
    if (Niagara->IsActive()) Niagara->DeactivateImmediate();
    Niagara->SetVisibility(false);
    bHasPublishedBoxBounds = false;
    bHasPublishedNiagaraWeatherParams = false;
}
void AWeatherRuntimeActor::SetSurfaceMaterial(UMaterialInterface* M) { if (IsValid(Surface)) Surface->SetMaterial(M); }
void AWeatherRuntimeActor::SetShaderLibraryMPC(UMaterialParameterCollection* InMPC) { if (IsValid(Surface)) Surface->SetShaderLibraryMPC(InMPC); }
void AWeatherRuntimeActor::SetRenderRadius(float Cm)
{
    if (FMath::IsFinite(Cm) && Cm>0.f) RenderRadiusCm=FMath::Min(Cm,3276800.f);
    if (IsValid(Surface)) Surface->SetRadius(RenderRadiusCm);
}
void AWeatherRuntimeActor::SetPrecipitationHeightLimit(const bool bInLimitHeight, const double InMaxHeightCm)
{
    bLimitPrecipitationHeight = bInLimitHeight;
    if (FMath::IsFinite(InMaxHeightCm))
    {
        MaxPrecipitationHeightCm = FMath::Clamp(InMaxHeightCm, -1.0e8, 1.0e8);
    }
}
void AWeatherRuntimeActor::SetWaterBounds(const TArray<FWeatherWaterBox>& InBounds)
{
    if (IsValid(Surface)) Surface->SetWaterBounds(InBounds);
}
bool AWeatherRuntimeActor::HasSurfaceDeposits() const { return Surface && Surface->HasDeposits(); }
float AWeatherRuntimeActor::GetSurfaceCoverage() const { return IsValid(Surface) ? Surface->GetCoverage() : 0.f; }
UTextureRenderTarget2D* AWeatherRuntimeActor::GetRoofDepthRenderTarget() const
{
    return IsValid(Surface) ? Surface->GetRoofDepthRenderTarget() : nullptr;
}
void AWeatherRuntimeActor::SetWeatherCamera(USceneComponent* Camera) { WeatherCamera=Camera; }
void AWeatherRuntimeActor::ConfigureWeather(const FString& Preset,float Level,USceneComponent* Camera)
{
    SetWeatherCamera(Camera);
    const bool bIsClear = Preset.Equals(TEXT("clear"), ESearchCase::IgnoreCase) || !FMath::IsFinite(Level) || Level <= 0.f;
    if (!bIsClear)
    {
        // Preserve the previous bSnow kind while fading out to Clear so stopping snow never morphs into rain.
        bSnow = Preset.Contains(TEXT("snow"), ESearchCase::IgnoreCase)
            || Preset.Contains(TEXT("blizzard"), ESearchCase::IgnoreCase)
            || Preset.Contains(TEXT("sleet"), ESearchCase::IgnoreCase);
    }
    Intensity = bIsClear ? 0.f : FMath::Clamp(Level, 0.f, 1.f);
    bRetireWhenDry = Intensity <= 0.f;
    if (IsValid(Surface)) Surface->SetPrecipitation(bSnow, Intensity);
    if (Precipitation && bUseCustomRain) Precipitation->Stop();
    ApplyCustomRainSettings();
}
void AWeatherRuntimeActor::Tick(float Dt)
{
    Super::Tick(Dt);
    UWorld* World=GetWorld();
    if (!World || GetNetMode()==NM_DedicatedServer) return;
    FVector Look=FVector::ForwardVector;
    FVector Right=FVector::RightVector;
    if (auto* Camera=WeatherCamera.Get())
    { LastObserver=Camera->GetComponentLocation(); Look=Camera->GetForwardVector(); Right=Camera->GetRightVector(); bHasObserver=true; }
    else if (const auto* PC=World->GetFirstPlayerController(); PC && PC->PlayerCameraManager)
    {
        LastObserver=PC->PlayerCameraManager->GetCameraLocation();
        const FQuat View=PC->PlayerCameraManager->GetCameraRotation().Quaternion();
        Look=View.GetForwardVector(); Right=View.GetRightVector(); bHasObserver=true;
    }
    if (!bHasObserver || !FMath::IsFinite(Dt) || Dt<=0.f) return;
    const bool bAboveHeightLimit = bLimitPrecipitationHeight
        && FMath::IsFinite(MaxPrecipitationHeightCm)
        && LastObserver.Z > MaxPrecipitationHeightCm;
    const float TargetIntensity = bAboveHeightLimit ? 0.f : Intensity;
    const float FadeRate = bAboveHeightLimit ? (1.f / 1.5f) : (1.f / 6.f);
    VisualIntensity = FMath::FInterpConstantTo(VisualIntensity, TargetIntensity, Dt, FadeRate);
    if (bRetireWhenDry && VisualIntensity <= 0.001f && (!IsValid(Surface) || !Surface->HasDeposits())) { Destroy(); return; }
    if (FVector::DistSquared(GetActorLocation(), LastObserver) > 1.0)
    {
        SetActorLocation(LastObserver,false,nullptr,ETeleportType::TeleportPhysics);
    }
    if (IsValid(Surface))
    {
        Surface->SetPrecipitation(bSnow, TargetIntensity);
        Surface->SetRates(WetnessRiseRate,WetnessDryRate,SnowAccumulationRate,SnowMeltRate);
        Surface->Update(LastObserver,Look,Dt);
    }
    if (VisualIntensity<=0.001f)
    {
        if (IsValid(Precipitation)) Precipitation->Stop();
        if (bUseCustomRain && IsValid(Niagara))
        {
            PushNiagaraWeatherParams(0.f);
            if (Niagara->IsActive()) Niagara->DeactivateImmediate();
            if (Niagara->IsVisible()) Niagara->SetVisibility(false);
            bHasPublishedBoxBounds = false;
            bHasPublishedNiagaraWeatherParams = false;
        }
        return;
    }
    const double Height=FMath::IsFinite(CaptureHeightOffset) ? CaptureHeightOffset : 1500.;
    if (bUseCustomRain && IsValid(Niagara))
    {
        const FVector DesiredNiagaraLoc = LastObserver + FVector(0.0, 0.0, Height);
        if (FVector::DistSquared(Niagara->GetComponentLocation(), DesiredNiagaraLoc) > 1.0)
        {
            Niagara->SetWorldLocation(DesiredNiagaraLoc);
        }
        const FVector SafeExtent(
            FMath::Max(200.0, FMath::IsFinite(WeatherBoxExtent.X) ? WeatherBoxExtent.X : 1800.0),
            FMath::Max(200.0, FMath::IsFinite(WeatherBoxExtent.Y) ? WeatherBoxExtent.Y : 1800.0),
            FMath::Max(200.0, FMath::IsFinite(WeatherBoxExtent.Z) ? WeatherBoxExtent.Z : 1200.0));
        const FVector BoxCenter = LastObserver + FVector(0.0, 0.0, Height * 0.25);

        bool bJustActivated = false;
        if (!IsValid(Surface) || Surface->HasRainImage())
        {
            if (!Niagara->IsVisible()) Niagara->SetVisibility(true);
            if (!Niagara->IsActive())
            {
                Niagara->Activate(true);
                bJustActivated = true;
                if (IsValid(Surface)) Surface->RefreshParticleBindings();
            }
        }
        PushNiagaraBoxBounds(BoxCenter, SafeExtent, bJustActivated);
        PushNiagaraWeatherParams(VisualIntensity, bJustActivated);
    }
    else if (IsValid(Precipitation))
    {
        const float Metres=FMath::IsFinite(PrecipitationRadiusMeters) ? FMath::Clamp(PrecipitationRadiusMeters,30.f,500.f) : WeatherField::DefaultRadiusM;
        Precipitation->DrawWeather(LastObserver,Look,Right,FMath::Min(RenderRadiusCm,Metres*100.f),Height,Dt,VisualIntensity,bSnow,Surface);
    }
}
