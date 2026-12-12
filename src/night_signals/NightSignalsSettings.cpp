#include "NightSignalsSettings.hpp"

#include <map>
#include "../util/MarketTime.hpp"

namespace
{
    const std::map<std::string, NightSignalsSettings::Signal> SIGNALS = {
        {"night_move", NightSignalsSettings::Signal::NightMove},
        {"close_sell_off", NightSignalsSettings::Signal::CloseSellOff},
        {"day_loser", NightSignalsSettings::Signal::DayLoser}};
    const std::map<std::string, NightSignalsSettings::Exit> EXITS = {
        {"first_hour", NightSignalsSettings::Exit::FirstHour},
        {"day_close", NightSignalsSettings::Exit::DayClose},
        {"next_open", NightSignalsSettings::Exit::NextOpen},
        {"night_end", NightSignalsSettings::Exit::NightEnd}};

    const std::string STEP_THE_DAY = "The night's move, traded in the day";
    const std::string STEP_THE_NIGHT = "Yesterday's fall, held overnight";
}

NightSignalsSettings
NightSignalsSettings::fromConfig(const json& config, const std::string& yesterday)
{
    NightSignalsSettings settings;
    json shared = config;
    shared.erase("variants");                          // the market's settings only: the variants are ours
    settings.market = OvernightSettings::fromConfig(shared, yesterday);

    json day = config.value("day", json::object());
    int firstHourEnd = MarketTime::minuteOfClock(day.value("first_hour_end", std::string()));
    int lastHourStart = MarketTime::minuteOfClock(day.value("last_hour_start", std::string()));
    settings.firstHourEndMinute = firstHourEnd >= 0 ? firstHourEnd : settings.firstHourEndMinute;
    settings.lastHourStartMinute = lastHourStart >= 0 ? lastHourStart : settings.lastHourStartMinute;

    for (const auto& entry : config.value("variants", json::array()))
    {
        Variant variant;
        variant.name = entry.value("name", std::string());
        auto signal = SIGNALS.find(entry.value("signal", std::string()));
        if (signal != SIGNALS.end())
            variant.signal = signal->second;
        auto exit = EXITS.find(entry.value("exit", std::string()));
        if (exit != EXITS.end())
            variant.exit = exit->second;
        variant.follow = entry.value("follow", variant.follow);
        variant.thresholdPercent = entry.value("threshold_percent", variant.thresholdPercent);
        settings.variants.push_back(variant);
    }
    return settings;
}

MorningSettings
NightSignalsSettings::forReport() const
{
    MorningSettings report = market.forReport();
    report.variants.clear();
    for (const auto& variant : variants)
    {
        MorningSettings::Variant named;
        named.name = variant.name;
        named.step = variant.entersAtTheOpen() ? STEP_THE_DAY : STEP_THE_NIGHT;
        report.variants.push_back(named);
    }
    return report;
}
