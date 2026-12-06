// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#if WITH_DEV_AUTOMATION_TESTS

#include "Weather/WeatherSurfaceComponent.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/StaticMesh.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/PlatformTime.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"

namespace WeatherRoofCaptureTests
{
    const FVector DeckCenter(1200.0, 1800.0, 400.0);
    constexpr double DeckTop = 450.0;
    struct FObservation
    {
        FVector Camera;
        FVector ExpectedGrid;
    };

    // Both the horizontal and vertical moves require a fresh readback. A previous
    // snapshot from the camera under the deck cannot satisfy a later observation.
    const FObservation Observations[] = {
        {FVector(900., 1800., 100.), FVector(900., 1800., 0.)},
        {FVector(1500., 2100., 700.), FVector(1500., 2100., 0.)},
        {FVector(1200., 1800., 6100.), FVector(1200., 1800., 10240.)}
    };

    bool AddSlab(UWorld* World, UStaticMesh* Cube, const FVector& Center, const FVector& Scale)
    {
        AActor* Actor = World->SpawnActor<AActor>();
        if (!Actor) return false;
        auto* Mesh = NewObject<UStaticMeshComponent>(Actor);
        Actor->AddInstanceComponent(Mesh);
        Actor->SetRootComponent(Mesh);
        Mesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
        Mesh->SetStaticMesh(Cube);
        Mesh->SetWorldLocation(Center);
        Mesh->SetWorldScale3D(Scale);
        Mesh->RegisterComponent();
        return Mesh->IsRegistered();
    }

    // Check two known surface depths as well as the public exposure result. A missing
    // ground mesh, a clear target or reading R16F rows as float32 must fail the fixture.
    float ReadDepth(const FWeatherOcclusionView& Mask, const FVector& Receiver)
    {
        const FVector Offset = Receiver - Mask.CaptureOrigin;
        const int32 X = FMath::FloorToInt((0.5 + Offset.Y / 9600.0) * Mask.Width);
        const int32 Y = FMath::FloorToInt((0.5 - Offset.X / 9600.0) * Mask.Height);
        if (X < 0 || X >= Mask.Width || Y < 0 || Y >= Mask.Height) return -1.f;
        return Mask.RoofDepth[Y * Mask.Width + X].GetFloat();
    }

    class FCheckRoofCapture final : public IAutomationLatentCommand
    {
    public:
        explicit FCheckRoofCapture(FAutomationTestBase& InTest) : Test(InTest) {}

        virtual ~FCheckRoofCapture() override
        {
            if (UWeatherSurfaceComponent* Component = Surface.Get())
            {
                Component->SetPrecipitation(false, 0.f);
                Component->Update(FVector::ZeroVector, FVector::ForwardVector, 0.1f);
            }
            if (World) World->DestroyWorld(false);
        }

        virtual bool Update() override
        {
            if (!World)
            {
                if (!SetUp()) return true;
                Timeout = FPlatformTime::Seconds() + 60.0;
            }
            UWeatherSurfaceComponent* Component = Surface.Get();
            if (!Component || !Capture.IsValid())
            {
                Test.AddError(TEXT("Capture fixture was destroyed before GPU readback."));
                return true;
            }
            const FObservation& Observation = Observations[ObservationIndex];
            World->SendAllEndOfFrameUpdates();
            Component->Update(Observation.Camera, FVector::ForwardVector, 0.1f);
            UTextureRenderTarget2D* Target = Capture->TextureTarget;
            if (Target && Target->GetFormat() != PF_R16F)
            {
                Test.AddError(FString::Printf(TEXT("Roof capture expected PF_R16F but got pixel format %d."),
                    static_cast<int32>(Target->GetFormat())));
                return true;
            }

            const FWeatherOcclusionView Mask = Component->GetOcclusionView();
            const bool bReady = Target && Mask.Width == 256 && Mask.Height == 256 && Mask.RoofDepth.Num() == 256 * 256
                && Mask.CaptureOrigin.Equals(Observation.ExpectedGrid, 0.01);
            const FVector Sheltered(DeckCenter.X, DeckCenter.Y, 0.);
            const FVector Adjacent(DeckCenter.Y, DeckCenter.X, 0.);
            const float DepthOverDeck = bReady ? ReadDepth(Mask, Sheltered) : -1.f;
            const float DepthOverGround = bReady ? ReadDepth(Mask, Adjacent) : -1.f;
            const double TopPlane = Observation.ExpectedGrid.Z + 30720.0;
            // Accommodate GPUs which truncate a half-float render-target write. A full
            // step is 16 cm in the central band and 32 cm at these high-band depths.
            const double DepthTolerance = TopPlane >= 32768.0 ? 32.0 : 16.0;
            const bool bHeightCorrect = FMath::Abs(DepthOverDeck - (TopPlane - DeckTop)) <= DepthTolerance
                && FMath::Abs(DepthOverGround - TopPlane) <= DepthTolerance;
            const bool bUnderDeck = bReady && Mask.BlocksPrecipitation(Sheltered);
            const bool bInnerCorner = bReady && Mask.BlocksPrecipitation(FVector(DeckCenter.X + 280., DeckCenter.Y - 280., 20.));
            const bool bDeckTop = bReady && Mask.BlocksPrecipitation(FVector(DeckCenter.X, DeckCenter.Y, DeckTop));
            const bool bAbove = bReady && Mask.BlocksPrecipitation(FVector(DeckCenter.X, DeckCenter.Y, 650.));
            const bool bOpenGround = bReady && Mask.BlocksPrecipitation(Adjacent);
            const bool bMirrored = bReady && (Mask.BlocksPrecipitation(FVector(-DeckCenter.X, DeckCenter.Y, 0.))
                || Mask.BlocksPrecipitation(FVector(DeckCenter.X, -DeckCenter.Y, 0.)));
            if (bReady && bHeightCorrect && bUnderDeck && bInnerCorner && !bDeckTop && !bAbove && !bOpenGround && !bMirrored)
            {
                if (++ObservationIndex < UE_ARRAY_COUNT(Observations)) return false;
                Test.TestTrue(TEXT("Roof capture is eligible at Low detail"), Capture->DetailMode == DM_Low);
                return true;
            }

            // Shader compilation can produce a provisional empty capture. Allow the normal
            // asynchronous recapture to replace it. One deadline bounds all observations.
            if (FPlatformTime::Seconds() < Timeout) return false;
            Test.AddError(FString::Printf(TEXT("Roof capture timed out at camera %s. Expected grid %s, got %s. ")
                TEXT("Readback %dx%d, %d samples. Depth over deck %.1f, over ground %.1f. ")
                TEXT("Blocked: under deck %d, inner corner %d, deck top %d, above %d, open ground %d, mirrored %d."),
                *Observation.Camera.ToString(), *Observation.ExpectedGrid.ToString(), *Mask.CaptureOrigin.ToString(),
                Mask.Width, Mask.Height, Mask.RoofDepth.Num(), DepthOverDeck, DepthOverGround,
                bUnderDeck, bInnerCorner, bDeckTop, bAbove, bOpenGround, bMirrored));
            return true;
        }

    private:
        bool SetUp()
        {
            const UWorld::InitializationValues Values = UWorld::InitializationValues()
                .AllowAudioPlayback(false).CreatePhysicsScene(false).CreateNavigation(false)
                .CreateAISystem(false).ShouldSimulatePhysics(false);
            // A rooted transient world owns both actors across latent frames. Rendering is driven
            // by the production immediate scene capture, independent of the editor's main viewport.
            World = UWorld::CreateWorld(EWorldType::Game, false, NAME_None, nullptr, true, ERHIFeatureLevel::Num, &Values);
            if (!Test.TestTrue(TEXT("Transient world has a rendering scene"), World && World->Scene)) return false;
            UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
            if (!Test.TestNotNull(TEXT("Built-in cube roof"), Cube)) return false;
            // A real ground surface is visible beside the bridge. At the sheltered probe,
            // the same ground is covered by the 8 m x 8 m deck.
            if (!Test.TestTrue(TEXT("Bridge deck registered"), AddSlab(World, Cube, DeckCenter, FVector(8., 8., 1.)))
                || !Test.TestTrue(TEXT("Ground registered"), AddSlab(World, Cube, FVector(0., 0., -50.), FVector(66., 66., 1.))))
                return false;
            AActor* Rig = World->SpawnActor<AActor>();
            if (!Test.TestNotNull(TEXT("Capture actor"), Rig)) return false;

            Capture = NewObject<USceneCaptureComponent2D>(Rig);
            Rig->AddInstanceComponent(Capture.Get());
            Rig->SetRootComponent(Capture.Get());
            Capture->DetailMode = DM_High;
            auto* Component = NewObject<UWeatherSurfaceComponent>(Rig);
            Rig->AddInstanceComponent(Component);
            Surface = Component;
            Component->Bind(Capture.Get(), nullptr, nullptr);
            Capture->RegisterComponent();
            Component->RegisterComponent();
            // Exercise rain capture without leaving wetness in the shared material bindings.
            Component->SetRates(0.f, 1.f, 0.f, 1.f);
            Component->SetPrecipitation(false, 1.f);
            return true;
        }

        FAutomationTestBase& Test;
        UWorld* World = nullptr;
        TWeakObjectPtr<UWeatherSurfaceComponent> Surface;
        TWeakObjectPtr<USceneCaptureComponent2D> Capture;
        int32 ObservationIndex = 0;
        double Timeout = 0;
    };
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FWeatherRoofCaptureRHITest, "ShaderLibrary.Weather.RoofCaptureRHI",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FWeatherRoofCaptureRHITest::RunTest(const FString&)
{
    if (!TestTrue(TEXT("Rendering is enabled"), GEngine && FApp::CanEverRender())) return false;
    for (const FWorldContext& Context : GEngine->GetWorldContexts())
    {
        if (Context.WorldType == EWorldType::PIE)
        {
            AddError(TEXT("End the active PIE session before running the isolated roof capture."));
            return false;
        }
    }
    ADD_LATENT_AUTOMATION_COMMAND(WeatherRoofCaptureTests::FCheckRoofCapture(*this));
    return true;
}

#endif
