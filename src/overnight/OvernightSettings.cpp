#include "OvernightSettings.hpp"

#include <map>
#include "../util/MarketTime.hpp"

namespace
{
    const std::map<std::string, OvernightSettings::Kind> KINDS = {
        {"night_held", OvernightSettings::Kind::NightHeld},
        {"close_to_open", OvernightSettings::Kind::CloseToOpen},
        {"open_to_close", OvernightSettings::Kind::OpenToClose},
        {"rsi", OvernightSettings::Kind::Rsi},
        {"meanrev", OvernightSettings::Kind::MeanReversion}};

    const std::string STEP_HELD = "A session held";
    const std::string STEP_RULE = "A live rule, at night";
}

OvernightSettings
OvernightSettings::fromConfig(const json& config, const std::string& yesterday)
{
    OvernightSettings settings;
    settings.start = config.value("start", std::string());
    settings.developmentEnd = config.value("development_end", std::string());
    settings.validationEnd = config.value("validation_end", std::string());
    settings.end = config.value("end", std::string());
    if (settings.end.empty())
        settings.end = yesterday;
    settings.dataStart = config.value("data_start", settings.start);

    json universe = config.value("universe", json::object());
    settings.stocks = universe.value("stocks", settings.stocks);
    settings.formationDays = universe.value("formation_days", settings.formationDays);
    settings.minPrice = universe.value("min_price", settings.minPrice);
    settings.prefilterDollarVolume = universe.value("prefilter_dollar_volume", settings.prefilterDollarVolume);
    settings.loadDollarVolume = universe.value("load_dollar_volume", settings.loadDollarVolume);
    settings.funds = config.value("funds", std::vector<std::string>());
    settings.notStocks = config.value("not_stocks", std::vector<std::string>());

    json night = config.value("night", json::object());
    settings.feed = night.value("feed", settings.feed);
    int startMinute = MarketTime::minuteOfClock(night.value("start", std::string()));
    int endMinute = MarketTime::minuteOfClock(night.value("end", std::string()));
    settings.nightStartMinute = startMinute >= 0 ? startMinute : settings.nightStartMinute;
    settings.nightEndMinute = endMinute >= 0 ? endMinute : settings.nightEndMinute;
    settings.minBars = night.value("min_bars", settings.minBars);

    settings.nightSlippagePercent = config.value("night_slippage_percent", settings.nightSlippagePercent);
    settings.daySlippagePercent = config.value("day_slippage_percent", settings.daySlippagePercent);
    settings.startingCapital = config.value("starting_capital", settings.startingCapital);
    settings.randomSeed = config.value("random_seed", settings.randomSeed);

    for (const auto& entry : config.value("variants", json::array()))
    {
        Variant variant;
        variant.name = entry.value("name", std::string());
        auto kind = KINDS.find(entry.value("kind", std::string()));
        if (kind != KINDS.end())
            variant.kind = kind->second;
        variant.period = entry.value("period", variant.period);
        variant.oversold = entry.value("oversold", variant.oversold);
        variant.overbought = entry.value("overbought", variant.overbought);
        variant.averagePeriod = entry.value("moving_average_period", variant.averagePeriod);
        variant.lookbackPeriod = entry.value("lookback_period", variant.lookbackPeriod);
        variant.entryZ = entry.value("entry_threshold", variant.entryZ);
        variant.exitZ = entry.value("exit_threshold", variant.exitZ);
        variant.stopLossPercent = entry.value("stop_loss_percent", variant.stopLossPercent);
        variant.takeProfitPercent = entry.value("take_profit_percent", variant.takeProfitPercent);
        settings.variants.push_back(variant);
    }
    settings.gates = config.value("gates", json::object());
    return settings;
}

MorningSettings
OvernightSettings::forReport() const
{
    json config = {{"start", start}, {"development_end", developmentEnd}, {"validation_end", validationEnd},
                   {"end", end}, {"starting_capital", startingCapital}, {"slippage_percent", nightSlippagePercent},
                   {"selection", {{"stocks", stocks + funds.size()}}}, {"gates", gates}};
    MorningSettings report = MorningSettings::fromConfig(config, end);
    for (const auto& variant : variants)
    {
        MorningSettings::Variant named;
        named.name = variant.name;
        named.step = variant.isRule() ? STEP_RULE : STEP_HELD;
        report.variants.push_back(named);
    }
    return report;
}
