#pragma once

#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include "../morning/MorningSettings.hpp"

using json = nlohmann::json;

/**
 * OvernightSettings
 *
 * overnight_app's rules, from config/overnight.json (see its comments): the dates, which stocks are traded, the
 * night's hours and data feed, the costs by day and by night, and each variant: a session held (the night, close
 * to open, or the regular day) or one of the live strategies' rules (RSI, MEANREV) traded on the night's bars.
 */
struct OvernightSettings
{
    enum class Kind
    {
        NightHeld,       // bought at the night's first bar, sold at its last
        CloseToOpen,     // bought at the 16:00 close, sold at the next 09:30 open
        OpenToClose,     // bought at the 09:30 open, sold at the 16:00 close
        Rsi,             // the live RSI rule on the night's bars
        MeanReversion    // the live MEANREV rule on the night's bars
    };

    struct Variant
    {
        std::string name;
        Kind kind = Kind::NightHeld;

        // RSI: bought below oversold, sold above overbought, over the last `period` closes
        int period = 14;
        double oversold = 30;
        double overbought = 70;

        // MEANREV: bought at z <= -entryZ, sold back at z >= -exitZ (z: the close against its average)
        int averagePeriod = 20;
        int lookbackPeriod = 20;
        double entryZ = 2.0;
        double exitZ = 0.0;

        // Both rules: out early at this loss or gain on the entry (0: never)
        double stopLossPercent = 0;
        double takeProfitPercent = 0;

        bool isRule() const { return kind == Kind::Rsi || kind == Kind::MeanReversion; }
        bool tradesTheNight() const { return kind != Kind::CloseToOpen && kind != Kind::OpenToClose; }
    };

    std::string start, developmentEnd, validationEnd, end, dataStart;
    size_t stocks = 20;                      // the most traded as of the start, kept for the whole study
    int formationDays = 60;
    double minPrice = 5.0;
    double prefilterDollarVolume = 5e6;
    double loadDollarVolume = 100e6;
    std::vector<std::string> funds;          // always traded too
    std::vector<std::string> notStocks;

    std::string feed = "boats";              // Alpaca's feed for the night's bars
    int nightStartMinute = 20 * 60;          // the evening before, New York time
    int nightEndMinute = 4 * 60;             // the morning of the trading day
    int minBars = 10;                        // a stock with fewer bars in a night isn't traded that night

    double nightSlippagePercent = 0.10;      // lost on each fill at night (wider spreads)
    double daySlippagePercent = 0.03;        // ... and in regular hours
    double startingCapital = 100000;
    unsigned randomSeed = 7;
    std::vector<Variant> variants;
    json gates = json::object();

    static OvernightSettings fromConfig(const json& config, const std::string& yesterday);
    MorningSettings forReport() const;

    // How long a night is, in minutes
    int nightMinutes() const { return 24 * 60 - nightStartMinute + nightEndMinute; }
};
