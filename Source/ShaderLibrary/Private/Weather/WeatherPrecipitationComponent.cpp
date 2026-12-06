// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#include "WeatherPrecipitationComponent.h"
#include "Async/ParallelFor.h"
#include "PrecipitationField.h"
#include "Weather/WeatherSurfaceComponent.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "Materials/MaterialInstanceDynamic.h"

struct FWeatherSpriteBatch
{
    WeatherField::FField Field;
    TArray<FVector> Positions;
    // The first job writes straight into Positions, which is also the mesh submission buffer.
    TArray<FVector> OtherPositions[WeatherField::FField::BatchCount - 1];
    int32 Capacity=0;
    int32 LowUsageFrames=0;
    int32 UnderwaterFrames=0;
    TOptional<bool> SnowMaterial;
};

UWeatherPrecipitationComponent::UWeatherPrecipitationComponent(const FObjectInitializer& ObjectInitializer)
    : Super(ObjectInitializer)
{
    PrimaryComponentTick.bCanEverTick=false;
    SetMobility(EComponentMobility::Movable);
    SetCollisionEnabled(ECollisionEnabled::NoCollision);
    SetGenerateOverlapEvents(false);
    SetCanEverAffectNavigation(false);
    SetCastShadow(false);
    SetReceivesDecals(false);
    SetVisibility(false);
    // SpriteParent is assigned via Blueprint/AssetRegistry rather than a hardcoded engine path.
}

bool UWeatherPrecipitationComponent::SetSpriteMaterial(bool Snow)
{
    if (!IsValid(SpriteParent)) return false;
    if (!SpriteMaterial)
    {
        SpriteMaterial=UMaterialInstanceDynamic::Create(SpriteParent,this);
        if (!SpriteMaterial) return false;
        static const FName TintName(TEXT("TintColorAndOpacity"));
        static const FName BackColorName(TEXT("BackColor"));
        static const FName OpacityFromTextureName(TEXT("OpacityFromTexture"));
        SpriteMaterial->SetVectorParameterValue(TintName, FLinearColor::White);
        SpriteMaterial->SetVectorParameterValue(BackColorName, FLinearColor::Transparent);
        SpriteMaterial->SetScalarParameterValue(OpacityFromTextureName, 1.f);
        SetMaterial(0,SpriteMaterial);
    }
    if (Batch->SnowMaterial.IsSet() && Batch->SnowMaterial.GetValue()==Snow) return true;
    auto& Shape=Snow ? SnowShape : RainShape;
    if (!Shape)
    {
        constexpr int32 Side=64;
        UTexture2D* Texture=UTexture2D::CreateTransient(Side,Side,PF_B8G8R8A8);
        if (!Texture || !Texture->GetPlatformData() || Texture->GetPlatformData()->Mips.Num() == 0) return false;
        auto& Mip=Texture->GetPlatformData()->Mips[0];
        auto* Pixels=static_cast<FColor*>(Mip.BulkData.Lock(LOCK_READ_WRITE));
        if (Pixels)
        {
            for (int32 Y=0;Y<Side;++Y) for (int32 X=0;X<Side;++X)
            {
                const float Alpha=WeatherField::SpriteAlpha(Snow,2.*(X+.5)/Side-1.,2.*(Y+.5)/Side-1.);
                FColor Color=Snow ? FColor(244,249,255) : FColor(173,204,226);
                Color.A=static_cast<uint8>(FMath::RoundToInt(255.f*Alpha));
                Pixels[Y*Side+X]=Color;
            }
        }
        Mip.BulkData.Unlock();
        if (!Pixels) return false;
        Texture->NeverStream=true; Texture->SRGB=true; Texture->Filter=TF_Bilinear;
        Texture->AddressX=TA_Clamp; Texture->AddressY=TA_Clamp;
        Texture->UpdateResource(); Shape=Texture;
    }
    static const FName SlateUIName(TEXT("SlateUI"));
    SpriteMaterial->SetTextureParameterValue(SlateUIName, Shape);
    Batch->SnowMaterial=Snow;
    return true;
}

void UWeatherPrecipitationComponent::Stop()
{
    SimulationTime = 0.;
    ReleaseSprites();
}

void UWeatherPrecipitationComponent::ReleaseSprites()
{
    if (IsVisible()) SetVisibility(false);
    if (!Batch) return;
    ClearAllMeshSections(); SetMaterial(0,nullptr);
    Batch.Reset(); SpriteMaterial=nullptr; RainShape=nullptr; SnowShape=nullptr;
}

void UWeatherPrecipitationComponent::DrawWeather(const FVector& Camera,const FVector& Forward,const FVector& CameraRight,
    double RadiusCm,double SourceHeight,float DeltaSeconds,float Strength,bool Snow,const UWeatherSurfaceComponent* Roof)
{
    UWorld* World = GetWorld();
    if (!World || !FMath::IsFinite(Strength) || Strength<=0.f) { Stop(); return; }
    if (!FMath::IsFinite(DeltaSeconds) || DeltaSeconds < 0.f || !FMath::IsFinite(RadiusCm) || !FMath::IsFinite(SourceHeight)
        || Camera.ContainsNaN() || Forward.ContainsNaN() || CameraRight.ContainsNaN()) return;
    const FWeatherOcclusionView Mask = IsValid(Roof) ? Roof->GetOcclusionView() : FWeatherOcclusionView{};
    if (IsValid(Roof) && Mask.RoofDepth.IsEmpty())
    {
        // Wait for the initial roof depth readback so unmasked particles never flash indoors on warmup.
        if (IsVisible()) SetVisibility(false);
        return;
    }
    if (Mask.IsUnderwater(Camera))
    {
        if (IsVisible()) SetVisibility(false);
        // A brief dip keeps the warm buffers; a sustained dive releases them while the clock is paused.
        if (Batch && ++Batch->UnderwaterFrames >= 90) ReleaseSprites();
        return;
    }
    if (!Batch) Batch = MakeShared<FWeatherSpriteBatch>();
    if (!SetSpriteMaterial(Snow)) return;
    SetWorldLocation(Camera);
    const FVector Eye = Camera + FVector(World->OriginLocation);
    FWeatherSpriteBatch& Sprites = *Batch;
    Sprites.UnderwaterFrames = 0;
    SimulationTime += DeltaSeconds;
    const double BatchTime = SimulationTime;
    const double TipOffset = Snow ? 0. : 20.;
    // ParallelFor joins before the game thread can replace any of the borrowed mask buffers.
    ParallelFor(WeatherField::FField::BatchCount, [&](int32 Index)
    {
        TArray<FVector>& Out = Index == 0 ? Sprites.Positions : Sprites.OtherPositions[Index - 1];
        Out.Reset();
        Sprites.Field.VisitBatch(Index, Eye.X, Eye.Y, Eye.Z, BatchTime, RadiusCm, SourceHeight, Strength, Snow,
            [&](const WeatherField::FDrop& P)
        {
            const FVector Pos(P.X, P.Y, P.Z);
            if (FVector::DotProduct(Pos, Forward) < -100. || Pos.SizeSquared() < 225. || P.Scale < .01) return;
            const FVector WorldCenter(Camera.X + P.X, Camera.Y + P.Y, Camera.Z + P.Z);
            if (Mask.BlocksPrecipitation(WorldCenter)) return;
            const FVector Facing = -Pos.GetSafeNormal();
            FVector Along, Across;
            double Length = P.Width;
            bool bUseCameraAxes = Snow;
            if (!Snow)
            {
                const FVector Velocity(P.VX, P.VY, P.VZ);
                const FVector Projected = Velocity - Facing * FVector::DotProduct(Velocity, Facing);
                const double Speed = Projected.Size();
                bUseCameraAxes = Speed <= 1.e-3;
                if (!bUseCameraAxes)
                {
                    Along = Projected / Speed;
                    Across = FVector::CrossProduct(Along, Facing);
                }
                Length = WeatherField::StreakLength(P.Width, Speed);
            }
            if (bUseCameraAxes)
            {
                Across = CameraRight - Facing * FVector::DotProduct(CameraRight, Facing);
                if (!Across.Normalize())
                {
                    FVector Other;
                    Facing.FindBestAxisVectors(Across, Other);
                }
                Along = FVector::CrossProduct(Facing, Across).GetSafeNormal();
            }
            Across *= .5 * P.Width * P.Scale;
            Along *= .5 * Length * P.Scale;
            const double BottomDropOffset = FMath::Max(TipOffset, FMath::Abs(Along.Z) + FMath::Abs(Across.Z));
            if (BottomDropOffset > 0.0
                && Mask.BlocksPrecipitation(FVector(WorldCenter.X, WorldCenter.Y, WorldCenter.Z - BottomDropOffset)))
            {
                return;
            }
            const int32 FirstVertex = Out.AddUninitialized(4);
            FVector* Quad = Out.GetData() + FirstVertex;
            Quad[0] = Pos - Across - Along;
            Quad[1] = Pos + Across - Along;
            Quad[2] = Pos + Across + Along;
            Quad[3] = Pos - Across + Along;
        });
    });

    TArray<FVector>& Points = Sprites.Positions;
    int32 TotalVerts = Points.Num();
    for (const TArray<FVector>& Group : Sprites.OtherPositions) TotalVerts += Group.Num();
    const int32 Count = TotalVerts / 4;
    bool bTrimStaging = false;
    bool bRebuildBuffers = Count > Sprites.Capacity;
    if (bRebuildBuffers)
    {
        // Reserve a little headroom so small, successive density increases reuse the same mesh.
        const int32 Growth = FMath::Max(Count, Sprites.Capacity + FMath::Min(256, Sprites.Capacity / 8));
        Sprites.Capacity = FMath::DivideAndRoundUp(Growth, 128) * 128;
        Sprites.LowUsageFrames = 0;
    }
    else if (Sprites.Capacity > 0 && (Count == 0 || (Sprites.Capacity > 512 && Count * 4 < Sprites.Capacity)))
    {
        if (++Sprites.LowUsageFrames >= 90)
        {
            Sprites.Capacity = FMath::DivideAndRoundUp(Count, 128) * 128;
            Sprites.LowUsageFrames = 0;
            bRebuildBuffers = true;
            for (TArray<FVector>& Group : Sprites.OtherPositions) Group.Shrink();
            bTrimStaging = true;
        }
    }
    else
    {
        Sprites.LowUsageFrames = 0;
    }
    if (!Count)
    {
        if (IsVisible()) SetVisibility(false);
        if (bTrimStaging)
        {
            Points.Empty();
            ClearAllMeshSections();
        }
        return;
    }
    // A single draw section retains stable index/UV buffers; padded quads have zero area.
    Points.Reserve(Sprites.Capacity * 4);
    for (const TArray<FVector>& Group : Sprites.OtherPositions) Points.Append(Group);
    Points.SetNumZeroed(Sprites.Capacity * 4, EAllowShrinking::No);
    if (bTrimStaging) Points.Shrink();
    if (bRebuildBuffers)
    {
        TArray<int32> Triangles; TArray<FVector2D> UV;
        Triangles.Reserve(Sprites.Capacity*6); UV.Reserve(Sprites.Capacity*4);
        for (int32 I=0;I<Sprites.Capacity;++I)
        {
            const int32 B=I*4;
            Triangles.Append({B,B+1,B+2,B,B+2,B+3});
            UV.Append({FVector2D(0,0),FVector2D(1,0),FVector2D(1,1),FVector2D(0,1)});
        }
        CreateMeshSection_LinearColor(0,Points,Triangles,{},UV,{},{},false,false);
    }
    else UpdateMeshSection_LinearColor(0,Points,{},{},{},{},false);
    if (!IsVisible()) SetVisibility(true);
}
