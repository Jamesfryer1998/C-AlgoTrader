#pragma once

#include <ostream>
#include <string>
#include <nlohmann/json.hpp>
#include "../morning/MorningRun.hpp"

using json = nlohmann::json;

/**
 * NightSignalsRun
 *
 * night_signals_app from start to finish: read config/night_signals.json, get the daily bars (data/pairs/) and
 * pick overnight_app's stocks, then for each trading day get the night before it (overnight_app's BOATS bars,
 * shared in data/overnight/minute/) and that day's and the day before's regular-hours 1-minute bars
 * (data/night_signals/minute/), trade each variant against its random control on the days that had a night, save
 * data/night_signals/report.json (the report the Research tab shows) and print the verdicts.
 *
 *   night_signals_app              development and validation only
 *   night_signals_app --holdout    the holdout too: once, at the end (recorded in data/night_signals/holdout_opened.json)
 *   night_signals_app --offline    only what's already downloaded
 */
class NightSignalsRun
{
    public:
        // algoConfig: the merged config; signalsConfig: config/night_signals.json; dataRoot: data/
        NightSignalsRun(const json& algoConfig, const json& signalsConfig, const std::string& dataRoot);

        // 0 when the report was saved. Options as morning_app's.
        int run(const MorningRun::Options& options);

        static void printUsage(std::ostream& out);

    private:
        json algoConfig;
        json signalsConfig;
        std::string dataRoot;
        std::string folder;
};
