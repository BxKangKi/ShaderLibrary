// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace WeatherField
{
    constexpr float DefaultRadiusM = 160.f;

    struct FSeed { float X, Y, Phase, Speed, Size, Density, Drift; };
    struct FDrop
    {
        double X,Y,Z;                  // Offset from the observer, in world axes and cm.
        double VX,VY,VZ;               // Velocity in cm/s, before view projection.
        double Width, Scale;
    };
    inline double Wrap(double Value, double Period) { return Value - Period*std::floor(Value/Period); }
    inline float Random(std::uint32_t& State)
    {
        State = State*747796405u + 2891336453u;
        const auto Word = ((State >> ((State >> 28u)+4u)) ^ State)*277803737u;
        return float((Word ^ (Word >> 22u)) >> 8u)*(1.f/16777216.f);
    }
    inline double StreakLength(double Width, double ProjectedSpeed)
    {
        // Exposure time turns transverse speed into visible trail length. Looking down
        // along a drop collapses its streak back to a small round bead.
        return Width + std::min(160., ProjectedSpeed*.055);
    }
    inline float SpriteAlpha(bool Snow, double X, double Y)
    {
        // UVs span [-1,1]. The single-channel coverage profile works independently of
        // world lighting. Rain has a soft transparent body and a narrow specular ridge.
        const double R2=X*X+Y*Y;
        if (R2>=1.) return 0.f;
        const double Edge=std::min(1., (1.-R2)*(Snow?4.:3.));
        if (Snow) return float(.88*Edge*(1.-.14*R2));
        const double Glint=std::exp(-20.*(X+.23)*(X+.23));
        return float(Edge*(.28+.38*Glint)*(1.-.25*Y*Y));
    }

    // Overlapping layers retain visible precipitation across the configured radius. Seeds belong
    // to world cells, so moving or rebasing the camera never drags existing streaks.
    template<int Half, int PerCell> class TLayer
    {
        static constexpr int Side=2*Half+1;
        struct FCell
        {
            std::int64_t X=0,Y=0;
            bool Valid=false;
            std::array<FSeed,PerCell> Seeds{};
        };
        std::array<FCell,Side*Side> Cells{};
        static int Slot(std::int64_t I)
        {
            const int Remainder = int(I % Side);
            return Remainder < 0 ? Remainder + Side : Remainder;
        }
        FCell& Get(std::int64_t X,std::int64_t Y)
        {
            auto& Cell=Cells[Slot(Y)*Side+Slot(X)];
            if (Cell.Valid && Cell.X==X && Cell.Y==Y) return Cell;
            Cell.X=X; Cell.Y=Y; Cell.Valid=true;
            std::uint32_t State=std::uint32_t(X)*0x8da6b343u ^ std::uint32_t(Y)*0xd8163841u ^ (Half*37u);
            for (auto& S:Cell.Seeds) S={Random(State),Random(State),Random(State),Random(State),Random(State),Random(State),Random(State)};
            return Cell;
        }
    public:
        static constexpr int RowsPerBatch = 4;
        static constexpr int BatchCount = (Side + RowsPerBatch - 1) / RowsPerBatch;

        template<class F> void VisitBatch(int Batch, double X,double Y,double Z,double Time,double MinRadius,double Radius,
                                     double Above,double Below,float Strength,bool Snow,F& Emit)
        {
            const double Pitch=Radius/Half, Height=Above+Below;
            if (!(Pitch > 0.)) return;
            const double TileX = std::floor(X / Pitch);
            const double TileY = std::floor(Y / Pitch);
            // The next double below 2^63 leaves room for every neighbouring cell offset.
            constexpr double CellLimit = 0x1p63;
            if (!(std::abs(TileX) < CellLimit && std::abs(TileY) < CellLimit)) return;
            const auto CX = std::int64_t(TileX), CY = std::int64_t(TileY);
            const double LocalX=Wrap(X,Pitch), LocalY=Wrap(Y,Pitch), VerticalPhase=Wrap(Z-Below,Height);
            const int FirstRow = Batch * RowsPerBatch - Half;
            const int EndRow = std::min(FirstRow + RowsPerBatch, Half + 1);
            // A run of Side consecutive coordinates maps one-to-one to the rolling cell slots.
            // Distinct row batches of the same frame can therefore update the cache concurrently.
            for (int DY=FirstRow; DY<EndRow; ++DY) for (int DX=-Half;DX<=Half;++DX)
            {
                auto& Tile=Get(CX+DX,CY+DY);
                for (const auto& S:Tile.Seeds)
                {
                    if (S.Density>=Strength) continue;
                    const double Speed=Snow ? 28.+38.*S.Speed : 850.+950.*S.Speed;
                    double PX=(DX+double(S.X))*Pitch-LocalX, PY=(DY+double(S.Y))*Pitch-LocalY;
                    double VX=0., VY=0.;
                    if (Snow)
                    {
                        const double A=Time*(.55+.35*S.Speed)+6.283185307*S.Drift;
                        const double Sine = std::sin(A), Cosine = std::cos(A);
                        PX+=24.*Sine; PY+=17.*Cosine;
                        VX=24.*(.55+.35*S.Speed)*Cosine; VY=-17.*(.55+.35*S.Speed)*Sine;
                    }
                    const double D2=PX*PX+PY*PY;
                    if (D2>=Radius*Radius || D2<MinRadius*MinRadius) continue;
                    const double D=std::sqrt(D2);
                    const double Outer=std::clamp((Radius-D)/(.09*Radius),0.,1.);
                    const double Inner=MinRadius>0. ? std::clamp((D-MinRadius)/(.20*MinRadius),0.,1.) : 1.;
                    const double Offset=Wrap(S.Phase*Height-Time*Speed-VerticalPhase,Height);
                    const double Vertical=std::min(1.,std::min(Offset,Height-Offset)/std::min(200.,Height*.08));
                    const double PZ=Offset-Below;
                    const double Distance=std::sqrt(D2+PZ*PZ);
                    const double Width=Snow ? std::max(1.8+4.*S.Size,Distance*.0012) : std::max(.75+1.15*S.Size,Distance*.0010);
                    Emit(FDrop{PX,PY,PZ,VX,VY,-Speed,Width,Outer*Inner*Vertical});
                }
            }
        }
    };
    class FField
    {
        using FClose=TLayer<3,28>;
        using FNear=TLayer<4,32>;
        using FWide=TLayer<6,18>;
        FClose Close;
        FNear Near;
        FWide Wide;
    public:
        static constexpr int BatchCount = FClose::BatchCount + FNear::BatchCount + FWide::BatchCount;
        template<class F> void VisitBatch(int Batch, double X, double Y, double Z, double Time, double Radius,
                                          double SourceHeight, float Strength, bool Snow, F Emit)
        {
            if (!(Radius > 0.) || !(Strength > 0.f) || Batch < 0 || Batch >= BatchCount) return;
            const double Inner=std::min(3600.,.40*Radius);
            const double CloseRadius=std::min(1400.,.45*Inner);
            const double Above=std::clamp(SourceHeight,600.,4500.);
            if (Batch < FClose::BatchCount)
                Close.VisitBatch(Batch,X,Y,Z,Time,0.,CloseRadius,std::min(Above,1200.)+500.,900.,Strength,Snow,Emit);
            else if (Batch < FClose::BatchCount + FNear::BatchCount)
                Near.VisitBatch(Batch-FClose::BatchCount,X,Y,Z,Time,.78*CloseRadius,Inner,Above+1000.,1600.,Strength,Snow,Emit);
            else
                Wide.VisitBatch(Batch-FClose::BatchCount-FNear::BatchCount,X,Y,Z,Time,.84*Inner,Radius,Above+3500.,3200.,Strength,Snow,Emit);
        }
    };
}
