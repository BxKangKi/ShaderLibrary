#include "Weather/WeatherRuntimeSubsystem.h"

#include "Components/SceneComponent.h"
#include "Engine/World.h"
#include "Weather/WeatherRuntimeActor.h"

void UWeatherRuntimeSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
    Super::Initialize(Collection);
    WorldCleanupHandle = FWorldDelegates::OnWorldCleanup.AddUObject(
        this,
        &UWeatherRuntimeSubsystem::HandleWorldCleanup);
}

void UWeatherRuntimeSubsystem::Deinitialize()
{
    DestroyActor();
    WeatherCamera.Reset();
    if (WorldCleanupHandle.IsValid())
    {
        FWorldDelegates::OnWorldCleanup.Remove(WorldCleanupHandle);
        WorldCleanupHandle = FDelegateHandle();
    }
    Super::Deinitialize();
}

void UWeatherRuntimeSubsystem::SetWeatherCamera(USceneComponent* InCamera)
{
    WeatherCamera = InCamera;
    if (auto* Actor = ActiveWeatherActor.Get())
    {
        Actor->SetWeatherCamera(InCamera);
    }
}

void UWeatherRuntimeSubsystem::ApplyWeather(const FString& InPreset, float InIntensity, bool bEnabled)
{
    UWorld* World = GetWorld();
    if (!IsValid(World) || World->bIsTearingDown || World->GetNetMode() == NM_DedicatedServer)
    {
        DestroyActor();
        return;
    }
    if (ActiveWorld.Get() != World)
    {
        DestroyActor();
        ActiveWorld = World;
    }

    const float Intensity = FMath::IsFinite(InIntensity) ? FMath::Clamp(InIntensity, 0.0f, 1.0f) : 0.0f;
    if (!bEnabled || Intensity <= 0.001f)
    {
        ClearWeather();
        return;
    }

    AWeatherRuntimeActor* Actor = ActiveWeatherActor.Get();
    if (!IsValid(Actor) || Actor->IsActorBeingDestroyed())
    {
        FActorSpawnParameters Params;
        Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
        Params.ObjectFlags |= RF_Transient;
        Actor = World->SpawnActor<AWeatherRuntimeActor>(
            AWeatherRuntimeActor::StaticClass(), FTransform::Identity, Params);
        ActiveWeatherActor = Actor;
    }
    if (IsValid(Actor) && !Actor->IsActorBeingDestroyed())
    {
        Actor->ConfigureWeather(InPreset.IsEmpty() ? FString(TEXT("Rain")) : InPreset, Intensity, WeatherCamera.Get());
    }
}

void UWeatherRuntimeSubsystem::ClearWeather()
{
    if (auto* Actor = ActiveWeatherActor.Get(); Actor && !Actor->IsActorBeingDestroyed())
    {
        Actor->ConfigureWeather(TEXT("clear"), 0.f, WeatherCamera.Get());
    }
}

AWeatherRuntimeActor* UWeatherRuntimeSubsystem::GetActiveWeatherActor() const
{
    return ActiveWeatherActor.Get();
}

void UWeatherRuntimeSubsystem::DestroyActor()
{
    AWeatherRuntimeActor* Actor = ActiveWeatherActor.Get();
    ActiveWeatherActor.Reset();
    ActiveWorld.Reset();
    if (IsValid(Actor) && !Actor->IsActorBeingDestroyed())
    {
        Actor->Destroy();
    }
}

void UWeatherRuntimeSubsystem::HandleWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources)
{
    if (ActiveWorld.Get() == World)
    {
        DestroyActor();
    }
}
