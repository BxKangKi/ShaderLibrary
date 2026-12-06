// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once
#include "CoreMinimal.h"
#include "ProceduralMeshComponent.h"
#include "WeatherPrecipitationComponent.generated.h"

class UMaterialInstanceDynamic;
class UMaterialInterface;
class UTexture2D;
class UWeatherSurfaceComponent;
struct FWeatherSpriteBatch;

/** World-anchored rain and snow sprites. One translucent mesh section serves the entire field. */
UCLASS()
class UWeatherPrecipitationComponent final : public UProceduralMeshComponent
{
    GENERATED_BODY()
public:
    UWeatherPrecipitationComponent(const FObjectInitializer& ObjectInitializer);
    void DrawWeather(const FVector& Camera,const FVector& Forward,const FVector& CameraRight,
        double RadiusCm,double SourceHeight,float DeltaSeconds,float Strength,bool Snow,const UWeatherSurfaceComponent* Roof);
    void Stop();
    void SetSpriteParent(UMaterialInterface* InParent) { SpriteParent = InParent; }
private:
    UPROPERTY(EditAnywhere, Category="Weather") TObjectPtr<UMaterialInterface> SpriteParent;
    UPROPERTY(Transient) TObjectPtr<UMaterialInstanceDynamic> SpriteMaterial;
    UPROPERTY(Transient) TObjectPtr<UTexture2D> RainShape;
    UPROPERTY(Transient) TObjectPtr<UTexture2D> SnowShape;
    TSharedPtr<FWeatherSpriteBatch> Batch;
    double SimulationTime = 0.;
    void ReleaseSprites();
    bool SetSpriteMaterial(bool Snow);
};
