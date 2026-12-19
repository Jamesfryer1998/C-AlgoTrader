#include "FourAmSettings.hpp"

#include "../util/MarketTime.hpp"

namespace
{
    const std::string AT_THE_OPEN = "open";
    const std::string STEP_FADE = "Fade the 04:00 jump";
    const std::string STEP_FOLLOW = "Follow the 04:00 jump";
}

FourAmSettings
FourAmSettings::fromConfig(const json& config, const std::string& yesterday)
{
    FourAmSettings settings;
    json shared = config;
    shared.erase("variants");                          // the market's settings only: the variants are ours
    settings.market = OvernightSettings::fromConfig(shared, yesterday);

    json preMarket = config.value("pre_market", json::object());
    int start = MarketTime::minuteOfClock(preMarket.value("start", std::string()));
    settings.preMarketStartMinute = start >= 0 ? start : settings.preMarketStartMinute;
    settings.jumpMinute = settings.preMarketStartMinute + preMarket.value("jump_minutes", 5);
    settings.preMarketSlippagePercent = preMarket.value("slippage_percent", settings.preMarketSlippagePercent);

    for (const auto& entry : config.value("variants", json::array()))
    {
        Variant variant;
        variant.name = entry.value("name", std::string());
        variant.fade = entry.value("fade", variant.fade);
        variant.thresholdPercent = entry.value("threshold_percent", variant.thresholdPercent);
        std::string exit = entry.value("exit", std::string());
        variant.exitAtTheOpen = exit == AT_THE_OPEN;
        int exitMinute = MarketTime::minuteOfClock(exit);
        variant.exitMinute = exitMinute >= 0 ? exitMinute : variant.exitMinute;
        settings.variants.push_back(variant);
    }
    return settings;
}

MorningSettings
FourAmSettings::forReport() const
{
    MorningSettings report = market.forReport();
    report.variants.clear();
    for (const auto& variant : variants)
    {
        MorningSettings::Variant named;
        named.name = variant.name;
        named.step = variant.fade ? STEP_FADE : STEP_FOLLOW;
        report.variants.push_back(named);
    }
    return report;
}
