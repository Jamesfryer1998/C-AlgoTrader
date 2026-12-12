#pragma once

#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include "../morning/MorningSettings.hpp"
#include "../overnight/OvernightSettings.hpp"

using json = nlohmann::json;

/**
 * FourAmSettings
 *
 * four_am_app's rules, from config/four_am.json. The dates, stocks, night hours and costs are read the way
 * overnight_app reads them (`market`). The jump is from the night's last price to the price `jump_minutes` into
 * the pre-market (04:00); each variant fades it (bets it overshot) or follows it, once it's at least
 * threshold_percent, and is out at a time in the pre-market or at the 09:30 open.
 */
struct FourAmSettings
{
    struct Variant
    {
        std::string name;
        bool fade = true;
        double thresholdPercent = 0.5;
        bool exitAtTheOpen = false;         // out at the 09:30 open, else at exitMinute
        int exitMinute = 4 * 60 + 30;
    };

    OvernightSettings market;
    int preMarketStartMinute = 4 * 60;
    int jumpMinute = 4 * 60 + 5;            // the jump is measured to the price here, and the trade goes in at it
    double preMarketSlippagePercent = 0.18;
    std::vector<Variant> variants;

    static FourAmSettings fromConfig(const json& config, const std::string& yesterday);
    MorningSettings forReport() const;
};
