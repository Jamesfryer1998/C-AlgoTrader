#pragma once

#include <ostream>
#include <string>
#include <nlohmann/json.hpp>
#include "../morning/MorningRun.hpp"

using json = nlohmann::json;

/**
 * OvernightRun
 *
 * overnight_app from start to finish: read config/overnight.json, get the daily bars (shared with pairs_app, in
 * data/pairs/) to pick the most traded stocks, download each night's 1-minute bars for them (data/overnight/minute/,
 * Alpaca's BOATS feed by default: 15 minutes late, free), trade each variant against its random control on the
 * nights that have bars, then save data/overnight/report.json (the report the Research tab shows) and print the
 * verdicts.
 *
 *   overnight_app              development and validation only
 *   overnight_app --holdout    the holdout too: once, at the end (recorded in data/overnight/holdout_opened.json)
 *   overnight_app --offline    only what's already downloaded
 */
class OvernightRun
{
    public:
        // algoConfig: the merged config; overnightConfig: config/overnight.json; dataRoot: data/
        OvernightRun(const json& algoConfig, const json& overnightConfig, const std::string& dataRoot);

        // 0 when the report was saved. Options as morning_app's.
        int run(const MorningRun::Options& options);

        static void printUsage(std::ostream& out);

    private:
        json algoConfig;
        json overnightConfig;
        std::string dataRoot;
        std::string folder;
};
