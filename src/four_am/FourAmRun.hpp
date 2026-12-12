#pragma once

#include <ostream>
#include <string>
#include <nlohmann/json.hpp>
#include "../morning/MorningRun.hpp"

using json = nlohmann::json;

/**
 * FourAmRun
 *
 * four_am_app from start to finish: read config/four_am.json, get the daily bars (data/pairs/) and pick
 * overnight_app's stocks, then for each trading day get the night before it (overnight_app's BOATS bars, shared in
 * data/overnight/minute/) and its 04:00-09:30 pre-market 1-minute bars (the usual history feed, SIP;
 * data/four_am/minute/), trade each variant against its random control on the days that had a night, save
 * data/four_am/report.json (the report the Research tab shows) and print the verdicts.
 *
 *   four_am_app              development and validation only
 *   four_am_app --holdout    the holdout too: once, at the end (recorded in data/four_am/holdout_opened.json)
 *   four_am_app --offline    only what's already downloaded
 */
class FourAmRun
{
    public:
        // algoConfig: the merged config; fourAmConfig: config/four_am.json; dataRoot: data/
        FourAmRun(const json& algoConfig, const json& fourAmConfig, const std::string& dataRoot);

        // 0 when the report was saved. Options as morning_app's.
        int run(const MorningRun::Options& options);

        static void printUsage(std::ostream& out);

    private:
        json algoConfig;
        json fourAmConfig;
        std::string dataRoot;
        std::string folder;
};
