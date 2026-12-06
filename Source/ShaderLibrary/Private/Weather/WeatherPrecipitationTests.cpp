// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#if WITH_DEV_AUTOMATION_TESTS
#include "PrecipitationField.h"
#include "Weather/WeatherSurfaceComponent.h"
#include "Misc/AutomationTest.h"
#include "Math/Float16.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialParameterCollection.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FWeatherPrecipitationTest,"ShaderLibrary.Weather.PrecipitationAndBindings",
    EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)

bool FWeatherPrecipitationTest::RunTest(const FString&)
{
    using namespace WeatherField;
    WeatherField::FField Field;
    for (bool Snow : {false,true})
    {
        int32 Count=0, Distant=0;
        bool CorrectSpeed=true;
        for (int Batch = 0; Batch < WeatherField::FField::BatchCount; ++Batch)
        {
            Field.VisitBatch(Batch,-24601.,15003.,304.,17.,16000.,1500.,1.f,Snow,[&](const FDrop& P)
            {
                ++Count;
                Distant+=P.X*P.X+P.Y*P.Y>12000.*12000.;
                CorrectSpeed &= Snow ? -P.VZ>=45. && -P.VZ<=110. : -P.VZ>=850. && -P.VZ<=1800.;
            });
        }
        TestTrue(TEXT("Field visible on the first frame"),Count>0);
        TestTrue(TEXT("Drops reach beyond 120 metres"),Distant>100);
        TestTrue(TEXT("Preset fall speed"),CorrectSpeed);
    }
    TestTrue(TEXT("Faster rain produces a longer streak"),StreakLength(2.,1600.)>StreakLength(2.,900.));
    TestTrue(TEXT("Translucent rain"),SpriteAlpha(false,0.,0.)>0.f && SpriteAlpha(false,0.,0.)<.6f);
    TestEqual(TEXT("Round snow coverage"),SpriteAlpha(true,.6,.2),SpriteAlpha(true,.2,.6));
    TestEqual(TEXT("Transparent sprite corners"),SpriteAlpha(true,.95,.95),0.f);
    FWeatherOcclusionView Mask;
    TestFalse(TEXT("No roof readback leaves the sky open"),Mask.BlocksPrecipitation(FVector::ZeroVector));
    const FFloat16 IncompleteDepth[] = {FFloat16(100.f)};
    Mask.Width = Mask.Height = 2;
    Mask.RoofDepth = MakeArrayView(IncompleteDepth);
    TestFalse(TEXT("Incomplete roof readback cannot be indexed"), Mask.BlocksPrecipitation(FVector::ZeroVector));

    FWeatherWaterBox Box;
    Box.HalfExtent = FVector(50., 30., 10.);
    Box.LocalToWorld = FTransform(FRotator(0., 45., 0.), FVector(100., 50., 0.), FVector(3., 1., 1.));
    const FWeatherWaterBox Boxes[] = {Box};
    Mask.WaterBoxes = MakeArrayView(Boxes);
    TestTrue(TEXT("Rotated scaled box contains a local underwater point"),
        Mask.IsUnderwater(Box.LocalToWorld.TransformPosition(FVector(48., 28., -3.))));
    TestFalse(TEXT("Rotated scaled box excludes a point beyond its edge"),
        Mask.IsUnderwater(Box.LocalToWorld.TransformPosition(FVector(51., 28., -3.))));
    Mask.WaterBoxes = TConstArrayView<FWeatherWaterBox>();
    // A top-down capture stores distance from the top plane in binary16. In row zero
    // (+X) the left texel sees ground, the right texel sees the bridge deck at Z=450.
    const FFloat16 Depths[] = {FFloat16(30720.f), FFloat16(30270.f), FFloat16(0.f), FFloat16(61440.f)};
    Mask.RoofDepth = MakeArrayView(Depths);
    Mask.Width = Mask.Height = 2;
    TestTrue(TEXT("Below the deck in the +X,+Y quadrant is sheltered"), Mask.BlocksPrecipitation(FVector(100., 100., 100.)));
    TestFalse(TEXT("Top of the deck is exposed"), Mask.BlocksPrecipitation(FVector(100., 100., 450.)));
    TestFalse(TEXT("Above the deck is exposed"), Mask.BlocksPrecipitation(FVector(100., 100., 800.)));
    TestFalse(TEXT("Adjacent ground does not mask itself"), Mask.BlocksPrecipitation(FVector(100., -100., 0.)));
    TestFalse(TEXT("Zero/cleared texel is open"), Mask.BlocksPrecipitation(FVector(-100., -100., 0.)));
    TestFalse(TEXT("Far-plane texel is open"), Mask.BlocksPrecipitation(FVector(-100., 100., 0.)));
    TestFalse(TEXT("Outside capture remains open"), Mask.BlocksPrecipitation(FVector(0., 9000., 0.)));

    // Model a GPU rounding depth 40031 down to 40000 cm (one half-float step
    // is 32 cm here). The true top is at 40960 - 40031 = 929 cm.
    const FFloat16 HighBand[] = {FFloat16(40000.f)};
    Mask.RoofDepth = MakeArrayView(HighBand);
    Mask.Width = Mask.Height = 1;
    const FVector Rebased(-125000., 83000., -67000.);
    Mask.CaptureOrigin = Rebased + FVector(0., 0., 10240.);
    TestFalse(TEXT("Quantized deck top remains exposed after origin shift"),
        Mask.BlocksPrecipitation(Rebased + FVector(0., 0., 929.)));
    TestTrue(TEXT("Sheltered receiver remains blocked after origin shift"),
        Mask.BlocksPrecipitation(Rebased + FVector(0., 0., 829.)));
    Mask.bOceanEnabled = true;
    Mask.OceanHeight = 20.;
    TestTrue(TEXT("Water hides submerged drops outside capture"),Mask.BlocksPrecipitation(FVector(0.,9000.,10.)));
    auto* MPC=LoadObject<UMaterialParameterCollection>(nullptr,TEXT("/ShaderLibrary/MPC_ShaderLibrary.MPC_ShaderLibrary"));
    TestTrue(TEXT("Bundled ShaderLibrary MPC"),MPC!=nullptr);
    auto* Sprites=LoadObject<UMaterialInterface>(nullptr,TEXT("/Engine/EngineMaterials/Widget3DPassThrough_Translucent.Widget3DPassThrough_Translucent"));
    TestTrue(TEXT("Cooked translucent sprite material"),Sprites && Sprites->GetBlendMode()==BLEND_Translucent);
    return true;
}
#endif
