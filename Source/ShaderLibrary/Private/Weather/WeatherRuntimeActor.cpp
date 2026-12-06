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
    if (Niagara)
    {
        const UNiagaraSystem* Asset = Niagara->GetAsset();
        bUseCustomRain = Asset && Asset->GetPathName() != TEXT("/ShaderLibrary/Weather/NG_Weather.NG_Weather");
        Niagara->DeactivateImmediate();
        Niagara->SetVisibility(false);
        if (!bUseCustomRain) Niagara->SetComponentTickEnabled(false);
    }
    if (Surface)
    {
        Surface->Bind(SceneCapture, bUseCustomRain ? Niagara.Get() : nullptr, SurfaceDecal);
        Surface->BindCoarseCapture(CoarseSceneCapture);
        Surface->SetPrecipitation(bSnow, Intensity);
    }
    ApplyCustomRainSettings();
}

void AWeatherRuntimeActor::ApplyCustomRainSettings()
{
    if (!bUseCustomRain || !Niagara) return;
    const bool Rain = !bSnow && Intensity > 0.f;
    Niagara->SetVariableFloat(TEXT("RainIntensity"), Rain ? Intensity : 0.f);
    Niagara->SetVariableFloat(TEXT("Intensity"), Intensity);
    Niagara->SetVariableFloat(TEXT("WeatherIntensity"), Intensity);
    if (!Rain)
    {
        if (Niagara->IsActive()) Niagara->DeactivateImmediate();
        Niagara->SetVisibility(false);
    }
}
void AWeatherRuntimeActor::SetSurfaceMaterial(UMaterialInterface* M) { if (Surface) Surface->SetMaterial(M); }
void AWeatherRuntimeActor::SetRenderRadius(float Cm)
{
    if (FMath::IsFinite(Cm) && Cm>0.f) RenderRadiusCm=FMath::Min(Cm,3276800.f);
    if (Surface) Surface->SetRadius(RenderRadiusCm);
}
void AWeatherRuntimeActor::SetWaterBounds(const TArray<FWeatherWaterBox>& InBounds)
{
    if (Surface) Surface->SetWaterBounds(InBounds);
}
bool AWeatherRuntimeActor::HasSurfaceDeposits() const { return Surface && Surface->HasDeposits(); }
float AWeatherRuntimeActor::GetSurfaceCoverage() const { return Surface ? Surface->GetCoverage() : 0.f; }
void AWeatherRuntimeActor::SetWeatherCamera(USceneComponent* Camera) { WeatherCamera=Camera; }
void AWeatherRuntimeActor::ConfigureWeather(const FString& Preset,float Level,USceneComponent* Camera)
{
    SetWeatherCamera(Camera);
    bSnow=Preset.Contains(TEXT("snow"),ESearchCase::IgnoreCase) || Preset.Contains(TEXT("blizzard"),ESearchCase::IgnoreCase)
        || Preset.Contains(TEXT("sleet"),ESearchCase::IgnoreCase);
    Intensity=Preset.Equals(TEXT("clear"),ESearchCase::IgnoreCase) || !FMath::IsFinite(Level) ? 0.f : FMath::Clamp(Level,0.f,1.f);
    bRetireWhenDry = Intensity <= 0.f;
    if (Surface) Surface->SetPrecipitation(bSnow,Intensity);
    if (Precipitation && bUseCustomRain && !bSnow) Precipitation->Stop();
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
    VisualIntensity = FMath::FInterpConstantTo(VisualIntensity, Intensity, Dt, 1.f / 3.f);
    if (bRetireWhenDry && VisualIntensity <= 0.001f && (!Surface || !Surface->HasDeposits())) { Destroy(); return; }
    if (FVector::DistSquared(GetActorLocation(), LastObserver) > 1.0)
    {
        SetActorLocation(LastObserver,false,nullptr,ETeleportType::TeleportPhysics);
    }
    if (Surface)
    {
        Surface->SetRates(WetnessRiseRate,WetnessDryRate,SnowAccumulationRate,SnowMeltRate);
        Surface->Update(LastObserver,Look,Dt);
    }
    if (VisualIntensity<=0.001f)
    {
        if (Precipitation) Precipitation->Stop();
        return;
    }
    const double Height=FMath::IsFinite(CaptureHeightOffset) ? CaptureHeightOffset : 1500.;
    if (bUseCustomRain && !bSnow && Niagara)
    {
        Niagara->SetWorldLocation(LastObserver+FVector(0.,0.,Height));
        if (!Surface || Surface->HasRainImage())
        {
            if (!Niagara->IsVisible()) Niagara->SetVisibility(true);
            if (!Niagara->IsActive()) Niagara->Activate(true);
        }
    }
    else if (Precipitation)
    {
        const float Metres=FMath::IsFinite(PrecipitationRadiusMeters) ? FMath::Clamp(PrecipitationRadiusMeters,30.f,500.f) : WeatherField::DefaultRadiusM;
        Precipitation->DrawWeather(LastObserver,Look,Right,FMath::Min(RenderRadiusCm,Metres*100.f),Height,Dt,VisualIntensity,bSnow,Surface);
    }
}
