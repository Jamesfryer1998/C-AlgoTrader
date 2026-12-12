#pragma once

#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include "../morning/MorningSettings.hpp"
#include "../overnight/OvernightSettings.hpp"

using json = nlohmann::json;

/**
 * NightSignalsSettings
 *
 * night_signals_app's rules, from config/night_signals.json. The dates, stocks, night hours and costs are read
 * the way overnight_app reads them (`market`, an OvernightSettings with no variants of its own); each variant
 * is a signal and when its trade closes:
 *
 *   night_move       the night's move (yesterday's 16:00 close to the night's last price) of at least
 *                    threshold_percent, followed ("follow": true) or faded, from the 09:30 open
 *   close_sell_off   a fall of at least threshold_percent in yesterday's last hour (15:00 to the close): bought
 *                    at the close
 *   day_loser        a fall of at least threshold_percent from yesterday's open to its close: bought at the close
 *
 *   exits: first_hour (10:30), day_close (16:00), next_open (09:30), night_end (the night's last bar, 04:00)
 */
struct NightSignalsSettings
{
    enum class Signal { NightMove, CloseSellOff, DayLoser };
    enum class Exit { FirstHour, DayClose, NextOpen, NightEnd };

    struct Variant
    {
        std::string name;
        Signal signal = Signal::NightMove;
        Exit exit = Exit::FirstHour;
        bool follow = true;                 // night_move: trade the night's direction (else against it)
        double thresholdPercent = 1.0;

        // Bought or sold short at the 09:30 open (night_move), else bought at yesterday's close
        bool entersAtTheOpen() const { return signal == Signal::NightMove; }
    };

    OvernightSettings market;
    std::vector<Variant> variants;
    int firstHourEndMinute = 10 * 60 + 30;
    int lastHourStartMinute = 15 * 60;

    static NightSignalsSettings fromConfig(const json& config, const std::string& yesterday);
    MorningSettings forReport() const;
};
