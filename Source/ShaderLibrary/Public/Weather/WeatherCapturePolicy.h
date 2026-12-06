// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once
#include <algorithm>
#include <cmath>

namespace WeatherCapturePolicy
{
    struct FSoil { float Water = 0, Snow = 0, Exposure = 0; };
    struct FRates { float Wet = 0.045f, Dry = 0.0024f, Accumulate = 0.017f, Melt = 0.0045f; };
    enum class EWeather { Clear, Rain, Snow };

    inline void Advance(FSoil& Surface, EWeather Weather, float Intensity, bool Open,
                        double Seconds, float Site, const FRates& Rates = {})
    {
        if (!(Seconds > 0) || !(Site > 0)) return;
        // Integrate the exposure response over the entire interval, including time
        // spent off-screen. A newly uncovered receiver gains stock gradually. No new
        // precipitation reaches a currently covered receiver.
        const double InitialExposure = Surface.Exposure;
        const double ResponseRate = (Open ? 0.28 : 0.38) * Site;
        const double Response = -std::expm1(-ResponseRate * Seconds);
        const double OpenSeconds = Open
            ? std::max(0.0, Seconds + (InitialExposure - 1.0) * Response / ResponseRate)
            : 0.0;
        Surface.Exposure += float(((Open ? 1.0 : 0.0) - Surface.Exposure) * Response);

        const double Rain = Weather == EWeather::Rain ? Intensity : 0.0;
        const double Snow = Weather == EWeather::Snow ? Intensity : 0.0;
        const double MeltRate = Weather == EWeather::Snow ? 0.0 : Rates.Melt * Site * (1.0 + (4.0 / 3.0) * Rain);
        const double MeltDuration = MeltRate > 0.0 ? std::min(Seconds, Surface.Snow / MeltRate) : 0.0;
        const double Melted = std::min<double>(Surface.Snow, MeltRate * Seconds);
        const double Snowfall = Snow * Rates.Accumulate * Site * OpenSeconds;
        Surface.Snow = float(std::clamp(Surface.Snow - Melted + Snowfall, 0.0, 1.0));

        // Transfer the actual melted amount to liquid. Sheltered water evaporates more
        // slowly, and active rain reduces net evaporation even on uncovered ground.
        const double Evaporation = Rates.Dry * (Open ? 1.0 : 17.0 / 24.0) * Site * (1.0 - 0.85 * Rain);
        const double RainRate = Open ? Rain * Rates.Wet * Site : 0.0;
        const double Deficit = RainRate * (1.0 - InitialExposure);
        double Water = Surface.Water;
        auto ApplyFlow = [&](double Begin, double End, double MeltFlow)
        {
            if (End <= Begin) return;
            const double Net = MeltFlow + RainRate - Evaporation;
            auto Integrate = [&](double A, double B)
            {
                const double Dt = B - A;
                double Delta = Net * Dt;
                if (Deficit > 0.0)
                {
                    const double Start = A == 0.0 ? 1.0 : std::exp(-ResponseRate * A);
                    const double Change = Dt == Seconds ? Response : -std::expm1(-ResponseRate * Dt);
                    Delta -= Deficit * Start * Change / ResponseRate;
                }
                Water = std::clamp(Water + Delta, 0.0, 1.0);
            };
            // As a newly uncovered spot gets wetter, the flow may change from drying
            // to filling. Clamp at that minimum so time spent dry never becomes debt.
            if (Net > 0.0 && Deficit > Net)
            {
                const double Turn = std::log(Deficit / Net) / ResponseRate;
                if (Turn > Begin && Turn < End) { Integrate(Begin, Turn); Begin = Turn; }
            }
            Integrate(Begin, End);
        };
        // A full puddle can overflow during early melting, then evaporate once the
        // snow is gone. Splitting at that instant gives the same result on revisiting
        // a sleeping tile as following it through the intervening weather.
        ApplyFlow(0.0, MeltDuration, MeltRate);
        ApplyFlow(MeltDuration, Seconds, 0.0);
        Surface.Water = float(Water);
    }
}
