#include "OvernightRun.hpp"

#include <filesystem>
#include <iostream>
#include "OvernightBacktest.hpp"
#include "OvernightSettings.hpp"
#include "../morning/MorningData.hpp"
#include "../morning/MorningReport.hpp"
#include "../morning/ResearchProgress.hpp"
#include "../pairs/DailyPrices.hpp"
#include "../util/SaveData.hpp"

namespace fs = std::filesystem;

namespace
{
    const std::string OVERNIGHT_FOLDER = "overnight";
    const std::string REPORT_FILE = "report.json";
    const std::string TITLE = "OVERNIGHT: THE 23/5 NIGHT SESSION";
    const std::string COUNT_LABEL = "stocks";
    const std::string ALPACA = "alpaca";
    const std::string HISTORY_FEED = "history_feed";

    const std::string STAGE_TRADING = "Downloading and trading each night";
    const std::string STAGE_REPORT = "Writing the report";
    const int REPORT_INDENT = 1;
}

void
OvernightRun::printUsage(std::ostream& out)
{
    out << "Usage: overnight_app [--holdout] [--offline]\n\n"
        << "Backtests the night session (config/overnight.json) on 1-minute bars: holding the night against holding\n"
        << "16:00 to 09:30 and the regular day, and the live RSI and MEANREV rules traded at night, each against a\n"
        << "random control. Saves data/overnight/report.json.\n\n"
        << "  --holdout   also trade the holdout period. Do this once, when the rules are final (it's recorded)\n"
        << "  --offline   don't download: use only what's in data/pairs/ and data/overnight/\n";
}

OvernightRun::OvernightRun(const json& algoConfig, const json& overnightConfig, const std::string& dataRoot)
    : algoConfig(algoConfig), overnightConfig(overnightConfig), dataRoot(dataRoot),
      folder((fs::path(dataRoot) / OVERNIGHT_FOLDER).string())
{
}

int
OvernightRun::run(const MorningRun::Options& options)
{
    OvernightSettings settings = OvernightSettings::fromConfig(overnightConfig, ResearchProgress::yesterday());
    fs::create_directories(folder);
    ResearchProgress progress(folder);
    progress.save(ResearchProgress::RUNNING, "", 0, 0, true);

    std::string holdoutOpened = MorningHoldout::openedAt(folder);
    if (options.holdout)
    {
        std::vector<std::string> variants;
        for (const auto& variant : settings.variants)
            variants.push_back(variant.name);
        holdoutOpened = MorningHoldout::open(folder, variants);
    }

    // 1. Daily bars, to pick the stocks and for the day sessions
    DailyPrices::Request request{settings.dataStart, settings.end, settings.prefilterDollarVolume,
                                 settings.loadDollarVolume, options.offline, settings.funds};
    PriceMatrix prices;
    size_t downloads = 0;
    if (!DailyPrices::load(algoConfig, dataRoot, request, progress, prices, downloads))
    {
        progress.save(ResearchProgress::FAILED, "", 0, 0, true);
        return 1;
    }
    size_t first = prices.indexOnOrAfter(settings.start);
    size_t last = DailyPrices::indexOnOrBefore(prices, options.holdout ? settings.end : settings.validationEnd);
    TradingCosts costs(algoConfig);
    OvernightBacktest backtest(settings, prices, costs);
    std::vector<size_t> rows = backtest.universe(first);
    std::vector<std::string> symbols;
    for (size_t row : rows)
        symbols.push_back(prices.symbols[row]);
    std::cout << rows.size() << " stocks:";
    for (const auto& symbol : symbols)
        std::cout << " " << symbol;
    std::cout << std::endl;

    // 2. Each night with bars: every variant and its control. Nights before the feed's history begins are skipped
    //    by every variant, day sessions included, so all are compared over the same days.
    json nightConfig = algoConfig;
    nightConfig[ALPACA][HISTORY_FEED] = settings.feed;
    MorningData nights(nightConfig, folder, options.offline);

    MorningBacktest::Results results;
    results.title = TITLE;
    results.chosen = OvernightBacktest::CHOSEN;
    results.countLabel = COUNT_LABEL;
    results.symbols = static_cast<int>(rows.size());
    results.holdoutTraded = options.holdout;
    for (const auto& variant : settings.variants)
        for (const auto& selection : {OvernightBacktest::CHOSEN, MorningBacktest::RANDOM})
        {
            MorningBacktest::Line line;
            line.variant = variant.name;
            line.selection = selection;
            line.equity = settings.startingCapital;
            results.lines.push_back(line);
        }

    size_t firstTraded = last + 1;
    std::vector<OvernightBacktest::Entry> entries;
    for (size_t day = first; day <= last && day < prices.days.size(); day++)
    {
        progress.stage(STAGE_TRADING, day - first, last - first + 1);
        const std::string& date = prices.days[day];
        std::time_t from = 0, to = 0;
        backtest.nightTimes(date, from, to);
        OvernightBacktest::BarsBySymbol night = nights.minuteBarsBetween(date, symbols, from, to);
        bool anyTraded = false;
        for (const auto& [symbol, bars] : night)
            anyTraded = anyTraded || bars.size() >= static_cast<size_t>(settings.minBars);
        if (!anyTraded)
            continue;
        firstTraded = std::min(firstTraded, day);
        results.daysTraded++;

        for (size_t v = 0; v < settings.variants.size(); v++)
            for (bool control : {false, true})
            {
                MorningBacktest::Line& line = results.lines[2 * v + (control ? 1 : 0)];
                double pnl = backtest.day(settings.variants[v], rows, night, day, line.equity, control, entries, line);
                line.days.push_back(date);
                line.returns.push_back(line.equity > 0 ? pnl / line.equity : 0);
                line.equity += pnl;
            }
    }
    downloads += nights.downloads();
    if (firstTraded > last)
        std::cout << "No night had bars from the " << settings.feed << " feed: nothing to report" << std::endl;
    else
        std::cout << results.daysTraded << " nights with bars, the first ending " << prices.days[firstTraded]
                  << std::endl;

    // 3. SPY bought and held over the same days, for comparison
    results.lines.push_back(DailyPrices::buyAndHold(prices, std::min(firstTraded, last), last, settings.startingCapital));

    // 4. The verdicts
    progress.save(ResearchProgress::RUNNING, STAGE_REPORT, 0, 1, true);
    MorningReport report(settings.forReport(), results);
    report.print(std::cout);
    SaveData::write((fs::path(folder) / REPORT_FILE).string(),
                    report.toJson(holdoutOpened, downloads).dump(REPORT_INDENT));
    std::cout << "Saved " << (fs::path(folder) / REPORT_FILE).string() << " (" << downloads
              << " requests to Alpaca)" << std::endl;
    progress.save(ResearchProgress::FINISHED, STAGE_REPORT, 1, 1, true);
    return 0;
}
