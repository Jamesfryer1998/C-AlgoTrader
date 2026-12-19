#include "FourAmRun.hpp"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include "FourAmBacktest.hpp"
#include "FourAmSettings.hpp"
#include "../morning/MorningData.hpp"
#include "../morning/MorningReport.hpp"
#include "../morning/ResearchProgress.hpp"
#include "../pairs/DailyPrices.hpp"
#include "../util/MarketTime.hpp"
#include "../util/SaveData.hpp"

namespace fs = std::filesystem;

namespace
{
    const std::string FOUR_AM_FOLDER = "four_am";
    const std::string NIGHTS_FOLDER = "overnight";        // overnight_app's night bars, shared
    const std::string REPORT_FILE = "report.json";
    const std::string TITLE = "04:00: THE PRE-MARKET RESTART";
    const std::string COUNT_LABEL = "stocks";
    const std::string ALPACA = "alpaca";
    const std::string HISTORY_FEED = "history_feed";

    const std::string STAGE_TRADING = "Downloading and trading each day";
    const std::string STAGE_REPORT = "Writing the report";
    const int REPORT_INDENT = 1;
}

void
FourAmRun::printUsage(std::ostream& out)
{
    out << "Usage: four_am_app [--holdout] [--offline]\n\n"
        << "Backtests the 04:00 pre-market restart (config/four_am.json): the jump from the night's last price to\n"
        << "the price just after 04:00, faded or followed, out later in the pre-market or at the 09:30 open. Each\n"
        << "against a random control. Saves data/four_am/report.json.\n\n"
        << "  --holdout   also trade the holdout period. Do this once, when the rules are final (it's recorded)\n"
        << "  --offline   don't download: use only what's in data/pairs/, data/overnight/ and data/four_am/\n";
}

FourAmRun::FourAmRun(const json& algoConfig, const json& fourAmConfig, const std::string& dataRoot)
    : algoConfig(algoConfig), fourAmConfig(fourAmConfig), dataRoot(dataRoot),
      folder((fs::path(dataRoot) / FOUR_AM_FOLDER).string())
{
}

int
FourAmRun::run(const MorningRun::Options& options)
{
    FourAmSettings settings = FourAmSettings::fromConfig(fourAmConfig, ResearchProgress::yesterday());
    const OvernightSettings& market = settings.market;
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

    // 1. Daily bars: the stocks, and the 09:30 opens
    DailyPrices::Request request{market.dataStart, market.end, market.prefilterDollarVolume, market.loadDollarVolume,
                                 options.offline, market.funds};
    PriceMatrix prices;
    size_t downloads = 0;
    if (!DailyPrices::load(algoConfig, dataRoot, request, progress, prices, downloads))
    {
        progress.save(ResearchProgress::FAILED, "", 0, 0, true);
        return 1;
    }
    size_t first = prices.indexOnOrAfter(market.start);
    size_t last = DailyPrices::indexOnOrBefore(prices, options.holdout ? market.end : market.validationEnd);
    TradingCosts costs(algoConfig);
    FourAmBacktest backtest(settings, prices, costs);
    std::vector<size_t> rows = backtest.universe(first);
    std::vector<std::string> symbols;
    for (size_t row : rows)
        symbols.push_back(prices.symbols[row]);
    std::cout << rows.size() << " stocks:";
    for (const auto& symbol : symbols)
        std::cout << " " << symbol;
    std::cout << std::endl;

    // 2. The nights (overnight_app's feed and cache) and the pre-markets
    json nightConfig = algoConfig;
    nightConfig[ALPACA][HISTORY_FEED] = market.feed;
    MorningData nights(nightConfig, (fs::path(dataRoot) / NIGHTS_FOLDER).string(), options.offline);
    MorningData preMarkets(algoConfig, folder, options.offline);

    MorningBacktest::Results results;
    results.title = TITLE;
    results.chosen = FourAmBacktest::CHOSEN;
    results.countLabel = COUNT_LABEL;
    results.symbols = static_cast<int>(rows.size());
    results.holdoutTraded = options.holdout;
    for (const auto& variant : settings.variants)
        for (const auto& selection : {FourAmBacktest::CHOSEN, MorningBacktest::RANDOM})
        {
            MorningBacktest::Line line;
            line.variant = variant.name;
            line.selection = selection;
            line.equity = market.startingCapital;
            results.lines.push_back(line);
        }

    // 3. Each day that had a night (so every variant is compared over the same days)
    size_t firstTraded = last + 1;
    std::vector<int> sides;
    for (size_t day = first; day <= last && day < prices.days.size(); day++)
    {
        progress.stage(STAGE_TRADING, day - first, last - first + 1);
        const std::string& date = prices.days[day];
        std::time_t from = 0, to = 0;
        backtest.nightTimes(date, from, to);
        FourAmBacktest::BarsBySymbol night = nights.minuteBarsBetween(date, symbols, from, to);
        bool anyNight = std::any_of(night.begin(), night.end(), [&](const auto& stock) {
            return stock.second.size() >= static_cast<size_t>(market.minBars);
        });
        if (!anyNight)
            continue;
        FourAmBacktest::BarsBySymbol preMarket = preMarkets.minuteBarsBetween(
            date, symbols, MarketTime::atNewYorkMinute(date, settings.preMarketStartMinute),
            MarketTime::atNewYorkMinute(date, MarketTime::OPEN_MINUTE));
        firstTraded = std::min(firstTraded, day);
        results.daysTraded++;
        for (size_t v = 0; v < settings.variants.size(); v++)
            for (bool control : {false, true})
            {
                MorningBacktest::Line& line = results.lines[2 * v + (control ? 1 : 0)];
                double pnl = backtest.day(settings.variants[v], rows, night, preMarket, day, line.equity, control,
                                          sides, line);
                line.days.push_back(date);
                line.returns.push_back(line.equity > 0 ? pnl / line.equity : 0);
                line.equity += pnl;
            }
    }
    downloads += nights.downloads() + preMarkets.downloads();
    if (firstTraded > last)
        std::cout << "No night had bars from the " << market.feed << " feed: nothing to report" << std::endl;
    else
        std::cout << results.daysTraded << " days with a night, the first " << prices.days[firstTraded] << std::endl;

    // 4. SPY bought and held over the same days, for comparison
    results.lines.push_back(DailyPrices::buyAndHold(prices, std::min(firstTraded, last), last, market.startingCapital));

    // 5. The verdicts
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
