#include "NightSignalsRun.hpp"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include "NightSignalsBacktest.hpp"
#include "NightSignalsSettings.hpp"
#include "../morning/MorningData.hpp"
#include "../morning/MorningReport.hpp"
#include "../morning/ResearchProgress.hpp"
#include "../pairs/DailyPrices.hpp"
#include "../util/SaveData.hpp"

namespace fs = std::filesystem;

namespace
{
    const std::string SIGNALS_FOLDER = "night_signals";
    const std::string NIGHTS_FOLDER = "overnight";        // overnight_app's night bars, shared
    const std::string REPORT_FILE = "report.json";
    const std::string TITLE = "NIGHT SIGNALS: THE NIGHT AS A SIGNAL";
    const std::string COUNT_LABEL = "stocks";
    const std::string ALPACA = "alpaca";
    const std::string HISTORY_FEED = "history_feed";

    const std::string STAGE_TRADING = "Downloading and trading each day";
    const std::string STAGE_REPORT = "Writing the report";
    const int REPORT_INDENT = 1;

    // Does any variant need the regular-hours minute bars (10:30's price, or yesterday's last hour)?
    bool needsDayMinutes(const NightSignalsSettings& settings)
    {
        return std::any_of(settings.variants.begin(), settings.variants.end(), [](const auto& variant) {
            return variant.exit == NightSignalsSettings::Exit::FirstHour
                || variant.signal == NightSignalsSettings::Signal::CloseSellOff;
        });
    }
}

void
NightSignalsRun::printUsage(std::ostream& out)
{
    out << "Usage: night_signals_app [--holdout] [--offline]\n\n"
        << "Backtests trading on what the night session shows (config/night_signals.json): a big night move,\n"
        << "followed or faded in the day, and yesterday's late or all-day fall, bought at the close and sold at the\n"
        << "open or the night's end. Each against a random control. Saves data/night_signals/report.json.\n\n"
        << "  --holdout   also trade the holdout period. Do this once, when the rules are final (it's recorded)\n"
        << "  --offline   don't download: use only what's in data/pairs/, data/overnight/ and data/night_signals/\n";
}

NightSignalsRun::NightSignalsRun(const json& algoConfig, const json& signalsConfig, const std::string& dataRoot)
    : algoConfig(algoConfig), signalsConfig(signalsConfig), dataRoot(dataRoot),
      folder((fs::path(dataRoot) / SIGNALS_FOLDER).string())
{
}

int
NightSignalsRun::run(const MorningRun::Options& options)
{
    NightSignalsSettings settings = NightSignalsSettings::fromConfig(signalsConfig, ResearchProgress::yesterday());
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

    // 1. Daily bars: the stocks, and the opens and closes
    DailyPrices::Request request{market.dataStart, market.end, market.prefilterDollarVolume, market.loadDollarVolume,
                                 options.offline, market.funds};
    PriceMatrix prices;
    size_t downloads = 0;
    if (!DailyPrices::load(algoConfig, dataRoot, request, progress, prices, downloads))
    {
        progress.save(ResearchProgress::FAILED, "", 0, 0, true);
        return 1;
    }
    size_t first = std::max<size_t>(prices.indexOnOrAfter(market.start), 1);
    size_t last = DailyPrices::indexOnOrBefore(prices, options.holdout ? market.end : market.validationEnd);
    TradingCosts costs(algoConfig);
    NightSignalsBacktest backtest(settings, prices, costs);
    std::vector<size_t> rows = backtest.universe(first);
    std::vector<std::string> symbols;
    for (size_t row : rows)
        symbols.push_back(prices.symbols[row]);
    std::cout << rows.size() << " stocks:";
    for (const auto& symbol : symbols)
        std::cout << " " << symbol;
    std::cout << std::endl;

    // 2. The nights (overnight_app's feed and cache) and the regular-hours minutes
    json nightConfig = algoConfig;
    nightConfig[ALPACA][HISTORY_FEED] = market.feed;
    MorningData nights(nightConfig, (fs::path(dataRoot) / NIGHTS_FOLDER).string(), options.offline);
    MorningData days(algoConfig, folder, options.offline);
    bool dayMinutes = needsDayMinutes(settings);

    MorningBacktest::Results results;
    results.title = TITLE;
    results.chosen = NightSignalsBacktest::CHOSEN;
    results.countLabel = COUNT_LABEL;
    results.symbols = static_cast<int>(rows.size());
    results.holdoutTraded = options.holdout;
    for (const auto& variant : settings.variants)
        for (const auto& selection : {NightSignalsBacktest::CHOSEN, MorningBacktest::RANDOM})
        {
            MorningBacktest::Line line;
            line.variant = variant.name;
            line.selection = selection;
            line.equity = market.startingCapital;
            results.lines.push_back(line);
        }

    // 3. Each day that had a night (so every variant is compared over the same days)
    NightSignalsBacktest::BarsBySymbol yesterday, today;
    if (dayMinutes)
        yesterday = days.minuteBars(prices.days[first - 1], symbols);
    size_t firstTraded = last + 1;
    std::vector<int> sides;
    for (size_t day = first; day <= last && day < prices.days.size(); day++)
    {
        progress.stage(STAGE_TRADING, day - first, last - first + 1);
        const std::string& date = prices.days[day];
        if (dayMinutes)
            today = days.minuteBars(date, symbols);
        std::time_t from = 0, to = 0;
        backtest.nightTimes(date, from, to);
        NightSignalsBacktest::BarsBySymbol night = nights.minuteBarsBetween(date, symbols, from, to);
        bool anyNight = std::any_of(night.begin(), night.end(), [&](const auto& stock) {
            return stock.second.size() >= static_cast<size_t>(market.minBars);
        });
        if (anyNight)
        {
            firstTraded = std::min(firstTraded, day);
            results.daysTraded++;
            NightSignalsBacktest::Market session{night, today, yesterday};
            for (size_t v = 0; v < settings.variants.size(); v++)
                for (bool control : {false, true})
                {
                    MorningBacktest::Line& line = results.lines[2 * v + (control ? 1 : 0)];
                    double pnl = backtest.day(settings.variants[v], rows, session, day, line.equity, control, sides,
                                              line);
                    line.days.push_back(date);
                    line.returns.push_back(line.equity > 0 ? pnl / line.equity : 0);
                    line.equity += pnl;
                }
        }
        yesterday = std::move(today);
        today.clear();
    }
    downloads += nights.downloads() + days.downloads();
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
