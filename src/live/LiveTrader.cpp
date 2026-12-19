#include "LiveTrader.hpp"

#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include "../alpaca/AlpacaApi.hpp"
#include "../alpaca/AlpacaApi.hpp"
#include "../alpaca/AlpacaStream.hpp"
#include "../alpaca/FillLedger.hpp"
#include "../alpaca/OvernightQuoteBars.hpp"
#include "AroundTheClockFeed.hpp"
#include "BacktestDownloader.hpp"
#include "StartupSummary.hpp"
#include "../backtest/BacktestStream.hpp"
#include "../util/Config.hpp"
#include "../util/Defaults.hpp"
#include "../util/Format.hpp"
#include "../util/Log.hpp"
#include "../util/MarketTime.hpp"
#include "../util/OutputCapture.hpp"

namespace
{
    // How long a minute's table waits for stocks that haven't sent a bar (a quiet stock can have no IEX
    // trades, and so no bar, in a minute)
    const std::chrono::seconds WAIT_FOR_MISSING_BARS{8};

    // How often the main thread checks for Ctrl+C and overdue tables
    const std::chrono::milliseconds CHECK_INTERVAL{200};

    // performance.json is rewritten at most this often (a backtest runs many minutes a second); the last
    // figures are always saved at the end
    const std::chrono::seconds PERFORMANCE_SAVE_INTERVAL{1};

    // The start-up summary's labels
    const std::string MODE_LABEL = "Mode";
    const std::string ACCOUNT_LABEL = "Account";
    const std::string MARKET_LABEL = "Market";
    const std::string BARS_LABEL = "Bars";
    const std::string RISK_LABEL = "Risk";
    const std::string RECORDS_LABEL = "Records";
    const std::string PORTFOLIO = "portfolio";   // the stocks-and-strategies list in strategy.json (and --portfolio)
    // A portfolio chosen to trade instead of config/strategy.json's (the dashboard's "Trade these picks"), kept in
    // the data folder so deploys, which replace config/ from the repo, don't undo it: {"source": ..., "portfolio": [...]}
    const std::string ACTIVE_PORTFOLIO_FILE = "portfolio.json";
    const std::string PORTFOLIO_SOURCE = "source";
    const std::string RISK_KEY = "risk";
    const std::string STARTING_CAPITAL_KEY = "starting_capital";

    // The dashboard's status: the market clock is asked for again this often (it's an Alpaca request)
    const std::chrono::minutes MARKET_CLOCK_REFRESH{5};

    // How often a running trader looks for a portfolio chosen on the dashboard since it started
    const std::chrono::seconds PORTFOLIO_CHOICE_CHECK{30};
    const std::string RUNNING = "running", STOPPING = "stopping", STOPPED = "stopped";

    // Flattening: the closing orders' stop loss and take profit (the risk checks want both; they close
    // the whole position, so nothing is left for them to protect)
    const float FLATTEN_PROTECTION_PERCENT = 5;
    const std::string FLATTEN_STRATEGY = "flatten";

    // 23/5: the dashboard's box ({"on": true} in data/), and the config section the broker and night feed read
    const std::string ALPACA_KEY = "alpaca";
    const std::string TRADING_URL_KEY = "trading_url";
    const std::string AROUND_THE_CLOCK_FILE = "around_the_clock.json";
    const std::string AROUND_THE_CLOCK = "around_the_clock";
    const std::string AROUND_THE_CLOCK_ON = "on";
    const std::string AROUND_THE_CLOCK_LABEL = "23/5";
    const std::string STOP_LOSS_STRATEGY = "stop_loss";      // the trader's own stop loss / take profit at night
    const std::string TAKE_PROFIT_STRATEGY = "take_profit";
    const int FRIDAY = 5;
    const double PERCENT = 100.0;
    const std::time_t ONE_DAY = 24 * 60 * 60;

    bool aroundTheClockChosen(const std::string& dataRoot)
    {
        std::ifstream file(dataRoot + AROUND_THE_CLOCK_FILE);
        if (!file)
            return false;
        json chosen = json::parse(file, nullptr, false);
        return chosen.is_object() && chosen.value(AROUND_THE_CLOCK_ON, false);
    }

    double millisecondsSince(std::chrono::steady_clock::time_point start)
    {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }
}

std::atomic<bool> LiveTrader::stopRequested{false};
std::atomic<bool> LiveTrader::flattenRequested{false};

LiveTrader::LiveTrader(const json& config, const LiveOptions& options, const std::string& dataRoot)
    : config(withOptions(config, options)),
      options(options),
      dataRoot(dataRoot),
      tracker(this->config.value(STARTING_CAPITAL_KEY, Defaults::STARTING_CAPITAL)),
      dayEnd(this->config)
{
    aroundTheClock = !options.backtest && aroundTheClockChosen(dataRoot);
    if (aroundTheClock)
        this->config[AROUND_THE_CLOCK][AROUND_THE_CLOCK_ON] = true;   // for the broker's extended-hours orders
}

// The config with anything the command line overrides, e.g. --capital
json
LiveTrader::withOptions(json config, const LiveOptions& options)
{
    if (options.backtest && options.backtestCapital > 0)
        config[STARTING_CAPITAL_KEY] = options.backtestCapital;
    return config;
}

std::ostream&
LiveTrader::screen() const
{
    return options.quiet || options.silent ? Log::silent() : std::cout;
}

std::ostream&
LiveTrader::recap() const
{
    return options.silent ? Log::silent() : std::cout;
}

int
LiveTrader::run()
{
    stopRequested = false;
    flattenRequested = false;
    if (!loadPortfolio())
        return 1;
    createLanes();
    if (!openFeed() || !connectBroker())
        return 1;
    backfillLanes();
    openRecords();
    printStartup();

    startFeed();
    status.setState(RUNNING);
    saveStatus(true);
    waitUntilFinished();
    stopFeed();
    if (ledger)
        ledger->pollIfDue(true);   // the last fills before stopping
    savePerformance(true);
    status.setState(STOPPED);
    saveStatus(true);
    store->flush();   // finish writing the records before the recap
    printResultsHeading();
    session->printSummary(recap(), tickers);
    recap() << capital.describe(config.value(STARTING_CAPITAL_KEY, Defaults::STARTING_CAPITAL)) << std::endl;
    recap() << "Records saved in " << recordsDir << std::endl;
    collectResult();
    return switching ? SWITCH_PORTFOLIO : 0;
}

// ---------- Setting up ----------

// Trade a file's stocks and strategies instead of config/strategy.json's: a backtest's --portfolio, or the
// portfolio chosen on the dashboard (data/portfolio.json)
void
LiveTrader::useOtherPortfolio(const std::string& path)
{
    std::ifstream file(path);
    if (!file)
        throw std::runtime_error("Can't open the portfolio file " + path);
    json other = json::parse(file, nullptr, true, true);
    config[PORTFOLIO] = other.is_array() ? other : other.at(PORTFOLIO);
    portfolioSource = other.is_object() && other.contains(PORTFOLIO_SOURCE) ? other[PORTFOLIO_SOURCE].get<std::string>()
                                                                            : path;
}

// The portfolio file to trade instead of config/strategy.json's, if any: --portfolio, else data/portfolio.json
std::string
LiveTrader::otherPortfolioFile() const
{
    if (!options.backtestPortfolio.empty())
        return options.backtestPortfolio;
    std::string chosen = dataRoot + ACTIVE_PORTFOLIO_FILE;
    return std::filesystem::exists(chosen) ? chosen : "";
}

// Where this run's records go, under the data folder: the session's own, or a backtest's --records
std::string
LiveTrader::recordsFolder() const
{
    if (options.backtestRecords.empty())
        return session->recordsFolder();
    std::string folder = options.backtestRecords;
    while (!folder.empty() && folder.back() == '/')
        folder.pop_back();
    return folder;
}

bool
LiveTrader::loadPortfolio()
{
    chosenAtStart = chosenPortfolio();
    lastChoiceCheck = std::chrono::steady_clock::now();
    std::string other = otherPortfolioFile();
    try
    {
        if (!other.empty())
            useOtherPortfolio(other);
        portfolio = Portfolio::fromConfig(config);
    }
    catch (const std::exception& e)
    {
        std::cerr << "ERROR - " << e.what() << " (" << (other.empty() ? ConfigFiles::STRATEGY : other) << ")" << std::endl;
        return false;
    }
    if (options.backtestPortfolio.empty() && !other.empty())
        screen() << "Trading " << portfolioSource << " (" << other << "), not config/strategy.json's portfolio" << std::endl;

    // Alpaca's test feed only streams its fake symbol
    bool testFeed = config.value("alpaca", json::object()).value("data_feed", "") == AlpacaApi::TEST_FEED;
    if (!options.backtest && testFeed)
    {
        if (portfolio.size() > 1)
            screen() << "Test feed: only " << AlpacaApi::TEST_SYMBOL << " streams, so trading it alone with "
                      << portfolio.front().ticker << "'s strategies" << std::endl;
        portfolio.resize(1);
        portfolio.front().ticker = AlpacaApi::TEST_SYMBOL;
    }
    return true;
}

// One lane per stock: its prices and strategies
void
LiveTrader::createLanes()
{
    for (const auto& entry : portfolio)
    {
        auto lane = std::make_unique<StockLane>(entry);
        laneByTicker[lane->getTicker()] = lane.get();
        tickers.push_back(lane->getTicker());
        lanes.push_back(std::move(lane));
    }
    report = std::make_unique<MinuteReport>(tickers);
}

// Live: Alpaca's WebSocket stream. Backtest: the saved bars of the chosen days (downloading any that are missing).
bool
LiveTrader::openFeed()
{
    if (!options.backtest)
    {
        feed = std::make_unique<AlpacaStream>(config, tickers);
        if (aroundTheClock)
            feed = std::make_unique<AroundTheClockFeed>(std::move(feed),
                                                        std::make_unique<OvernightQuoteBars>(config, tickers));
        return true;
    }

    if (!options.backtestDay.empty())
    {
        BacktestDownloader downloader(config, dataRoot);
        if (!downloader.downloadMissing(tickers, options.backtestDay, options.backtestDays))
            return false;
    }

    auto stream = std::make_unique<BacktestStream>(dataRoot, tickers, options.backtestDay, options.backtestDays,
                                                 options.backtestSpeed);
    if (!stream->load())
        return false;
    const auto& days = stream->getDays();
    auto backtest = std::make_unique<BacktestSession>(config, days.front());
    backtestSession = backtest.get();
    session = std::move(backtest);
    result.firstDay = days.front();
    result.lastDay = days.back();
    feed = std::move(stream);
    return true;
}

// Live: Alpaca (check our keys work and the account is reachable). Backtest: the simulated broker.
bool
LiveTrader::connectBroker()
{
    if (!session)
        session = std::make_unique<AlpacaSession>(config, oms, tracker);
    if (!session->connect())
        return false;
    oms.setUp(config, &session->broker());
    return true;
}

// Each stock gets exactly the bars its strategies need (e.g. MEANREV lookback 120 needs 120), so it can
// decide from the first new bar
void
LiveTrader::backfillLanes()
{
    for (auto& lane : lanes)
        lane->backfill(feed->history(lane->getTicker(), lane->barsNeeded()));
}

// Trades and positions from the last run are reloaded (live), then each stock is checked against the broker.
// A backtest always starts fresh.
void
LiveTrader::openRecords()
{
    recordsDir = dataRoot + recordsFolder();
    if (options.backtest)
        TradeStore::removeFiles(recordsDir);

    store = std::make_unique<TradeStore>(recordsDir);
    if (!options.backtest)
    {
        // Our P&L from what Alpaca actually filled of our orders (the account is shared with other projects)
        std::string tradingUrl = config.value(ALPACA_KEY, json::object()).value(TRADING_URL_KEY,
                                                                                 AlpacaApi::PAPER_TRADING_URL);
        ledger = std::make_unique<FillLedger>(config, tradingUrl, recordsDir);
        ledger->pollIfDue(true);
    }
    oms.setMarketData(lanes.front()->getMarketData());
    oms.enablePersistence(store.get(), &tracker);
    carryPositionsIn();
    for (auto& lane : lanes)
    {
        oms.setMarketData(lane->getMarketData());
        oms.syncPosition(lane->getTicker());
    }
}

// A backtest given --positions starts holding them, each valued at its last close before the backtest (the
// back-filled bars), so the account starts at its capital as the live one did
void
LiveTrader::carryPositionsIn()
{
    if (!backtestSession)
        return;
    for (const auto& carried : options.backtestPositions)
    {
        auto lane = laneByTicker.find(carried.ticker);
        if (lane == laneByTicker.end())
        {
            std::cerr << "WARNING - " << carried.ticker << " isn't in config/strategy.json's portfolio, so the "
                      << "backtest doesn't hold it" << std::endl;
            continue;
        }
        const MarketData& bars = lane->second->getMarketData();
        double lastClose = bars.getData().empty() ? carried.averagePrice : bars.getLastClosePrice();
        backtestSession->startWithPosition(carried.ticker, carried.quantity, carried.averagePrice, lastClose);
        oms.setMarketData(bars);
        oms.recordCarriedPosition(carried.ticker, carried.quantity, carried.averagePrice);
    }
}

// Everything set up above, in one block (StartupSummary)
void
LiveTrader::printStartup()
{
    StartupSummary summary;
    summary.add(MODE_LABEL, session->describeMode());
    summary.add(ACCOUNT_LABEL, session->describeAccount());
    summary.add(MARKET_LABEL, session->describeMarketHours());
    summary.add(BARS_LABEL, feed->describe());
    summary.add(RISK_LABEL, config.contains(RISK_KEY) ? StartupSummary::describeRisk(config[RISK_KEY])
                                                      : lanes.front()->describeRisk());
    if (aroundTheClock)
        summary.add(AROUND_THE_CLOCK_LABEL, "on: extended-hours limit orders outside 09:30-16:00, held overnight, "
                                            "closed at the close before weekends and holidays");
    summary.add(RECORDS_LABEL, describeRecords());
    for (const auto& lane : lanes)
        summary.addStock(lane->getTicker(), lane->activeStrategies(), lane->backfilledBars(), lane->barsNeeded());
    summary.print(screen());
    describeRunForStatus();
}

// The startup summary's facts, for the dashboard
void
LiveTrader::describeRunForStatus()
{
    if (!writesStatus())
        return;
    json stocks = json::array();
    for (const auto& lane : lanes)
        stocks.push_back({{"ticker", lane->getTicker()}, {"strategies", lane->activeStrategies()},
                          {"bars_needed", lane->barsNeeded()}, {"backfilled", lane->backfilledBars()}});
    status.setRun({{"mode", session->describeMode()}, {"account", session->describeAccount()},
                   {"market", session->describeMarketHours()}, {"bars", feed->describe()},
                   {"risk", config.contains(RISK_KEY) ? StartupSummary::describeRisk(config[RISK_KEY])
                                                      : lanes.front()->describeRisk()},
                   {"records", describeRecords()}, {"backtest", options.backtest}, {"portfolio", portfolioSource},
                   {AROUND_THE_CLOCK, aroundTheClock},
                   {"starting_capital", config.value(STARTING_CAPITAL_KEY, Defaults::STARTING_CAPITAL)},
                   {"started_utc", MarketTime::formatUtc(std::time(nullptr))}, {"stocks", stocks}});
    json clock = session->marketClock();
    lastMarketClock = clock;
    status.setMarketClock(clock);
    noteTodaysClose(clock);
    noteBreakAhead(clock);
    lastClockCheck = std::chrono::steady_clock::now();
}

void
LiveTrader::saveStatus(bool now)
{
    if (writesStatus())
        status.save(*store, now, [this] { return PerformanceTracker::toJson(tracker.summary()); });
}

// From the main thread, about every CHECK_INTERVAL: a heartbeat for the dashboard (even with no bars, e.g.
// with the market closed), the stream's health, and the market clock now and then
void
LiveTrader::keepStatusFresh()
{
    if (!writesStatus())
        return;
    status.setConnected(feed->isConnected());
    auto now = std::chrono::steady_clock::now();
    if (now - lastClockCheck >= MARKET_CLOCK_REFRESH)
    {
        lastClockCheck = now;
        lastMarketClock = session->marketClock();
        status.setMarketClock(lastMarketClock);
        noteBreakAhead(lastMarketClock);
    }
    saveStatus(false);
}

// The kill switch: close every position at its last price, then the caller stops trading
void
LiveTrader::flattenAll()
{
    std::lock_guard<std::mutex> guard(tradingLock);
    screen() << "\nFlatten requested: closing every position, then stopping" << std::endl;
    for (auto& lane : lanes)
    {
        const std::string& ticker = lane->getTicker();
        float held = oms.heldQuantity(ticker);
        if (held == 0 || lane->getMarketData().getData().empty())
            continue;
        float price = lane->getMarketData().getLastClosePrice();
        Order exit(held > 0 ? OrderType::SELL : OrderType::BUY, ticker, std::fabs(held), price);
        exit.setStopLoss(FLATTEN_PROTECTION_PERCENT);
        exit.setTakeProfit(FLATTEN_PROTECTION_PERCENT);
        exit.setStrategy(FLATTEN_STRATEGY);
        OutputCapture notes;
        sendOrder(*lane, exit);
        std::string sent = notes.release();
        screen() << sent;
        status.addEvent(lane->getMarketData().getCurrentData().DateTime, ticker,
                        "Flatten: " + (held > 0 ? std::string("sell ") : std::string("buy ")) + Format::number(std::fabs(held), 0)
                        + " at ~" + Format::number(price));
    }
    saveStatus(true);
}

// e.g. "data/live: 43 orders and 5 positions restored"
std::string
LiveTrader::describeRecords() const
{
    std::string folder = config.value("marketDataBasePath", std::string(Defaults::DATA_FOLDER)) + recordsFolder();
    if (options.backtest)
        return folder;
    size_t orders = oms.getRestoredOrders(), positions = oms.getRestoredPositions();
    if (orders == 0 && positions == 0)
        return folder + ": starting fresh";
    return folder + ": " + std::to_string(orders) + " orders and " + std::to_string(positions) + " positions restored";
}

// ---------- Running ----------

void
LiveTrader::startFeed()
{
    feed->start([this](const MarketCondition& bar) { onBar(bar); },
                [this] { feedFinished = true; stopRequested = true; });
}

// Bars arrive on the feed's own thread. This one waits for Ctrl+C (or the end of a backtest), printing a
// minute's table if some stock still hasn't reported a while after the first one did.
void
LiveTrader::waitUntilFinished()
{
    while (!stopRequested)
    {
        std::this_thread::sleep_for(CHECK_INTERVAL);
        if (flattenRequested.exchange(false))
        {
            flattenAll();
            stopRequested = true;
            break;
        }
        {
            std::lock_guard<std::mutex> guard(reportLock);
            if (report->isOverdue(WAIT_FOR_MISSING_BARS))
                report->print(screen());
        }
        keepStatusFresh();
        closeQuietStocks();
        session->keepConnectionWarm();
        if (ledger)
            ledger->pollIfDue();
        if (readyToSwitchPortfolio())
        {
            switching = true;
            stopRequested = true;
        }
    }
}

// ---------- A portfolio chosen while running ----------

// data/portfolio.json as it is now ("" if there isn't one: config/strategy.json's portfolio)
std::string
LiveTrader::chosenPortfolio() const
{
    std::ifstream file(dataRoot + ACTIVE_PORTFOLIO_FILE);
    if (!file)
        return "";
    std::stringstream contents;
    contents << file.rdbuf();
    return contents.str();
}

// Every PORTFOLIO_CHOICE_CHECK, live: has the dashboard chosen another portfolio since this run loaded its own,
// and can it switch now without leaving anything behind (the market's closed and nothing's held)? Says so once
// when it has to wait.
bool
LiveTrader::readyToSwitchPortfolio()
{
    if (options.backtest || !options.backtestPortfolio.empty())
        return false;
    auto now = std::chrono::steady_clock::now();
    if (now - lastChoiceCheck < PORTFOLIO_CHOICE_CHECK)
        return false;
    lastChoiceCheck = now;
    if (chosenPortfolio() == chosenAtStart)
        return false;
    if (marketOpen() || holdsAnything())
    {
        if (!switchNoted)
            screen() << "\nA new portfolio was chosen on the dashboard: switching to it once the market's closed "
                     << "and nothing's held" << std::endl;
        switchNoted = true;
        return false;
    }
    screen() << "\nA new portfolio was chosen on the dashboard: switching to it now" << std::endl;
    return true;
}

// From Alpaca's clock when it's known (it knows holidays), else the regular hours
bool
LiveTrader::marketOpen() const
{
    if (lastMarketClock.value("known", false))
        return lastMarketClock.value("is_open", true);
    return MarketTime::isRegularSession(MarketTime::toNewYorkTime(std::time(nullptr)));
}

bool
LiveTrader::holdsAnything() const
{
    for (const auto& ticker : tickers)
        if (oms.heldQuantity(ticker) != 0)
            return true;
    return false;
}

// e.g. "=== Backtest results: 2025-11-03 to 2026-01-14 (50 days) ==="
void
LiveTrader::printResultsHeading() const
{
    if (!options.backtest)
    {
        recap() << "\n=== Session results ===" << std::endl;
        return;
    }
    int days = equityStats.days();
    recap() << "\n=== Backtest results: " << result.firstDay
            << (result.lastDay != result.firstDay ? " to " + result.lastDay : std::string())
            << " (" << days << (days == 1 ? " day" : " days") << ") ===" << std::endl;
}

void
LiveTrader::stopFeed()
{
    if (!feedFinished)
        screen() << "\nStopping..." << std::endl;
    status.setState(STOPPING);
    saveStatus(true);
    feed->stop();

    std::lock_guard<std::mutex> guard(reportLock);
    report->print(screen());
}

// ---------- Flat by the close ----------

std::optional<Order>
LiveTrader::closeForTheDay(const std::string& ticker, float held, float price, const std::string& day)
{
    if (held == 0 || closedOnDay[ticker] == day)
        return std::nullopt;   // flat, or already sent today (the fill may not have reached us yet)
    closedOnDay[ticker] = day;
    return DayEnd::closingOrder(ticker, held, price);
}

// Live, from the main thread: a stock with no bar since the close time came (the IEX feed has quiet minutes)
// is closed by the clock instead, at its last price
void
LiveTrader::closeQuietStocks()
{
    if (options.backtest || !dayEnd.isOn() || !closesToday())
        return;
    std::string now = MarketTime::toNewYorkTime(std::time(nullptr));
    if (!MarketTime::isRegularSession(now)
        || dayEnd.phaseAt(MarketTime::minuteOfDay(now), todaysCloseMinute) != DayEnd::Phase::Close)
        return;
    std::lock_guard<std::mutex> guard(tradingLock);
    for (auto& lane : lanes)
    {
        const std::string& ticker = lane->getTicker();
        if (lane->getMarketData().getData().empty())
            continue;
        float price = lane->getMarketData().getLastClosePrice();
        std::optional<Order> close = closeForTheDay(ticker, oms.heldQuantity(ticker), price, MarketTime::datePart(now));
        if (!close)
            continue;
        OutputCapture notes;
        sendOrder(*lane, *close);
        screen() << notes.release();
        status.addEvent(now, ticker, "End of day: " + std::string(close->isBuy() ? "buy " : "sell ")
                        + Format::number(close->getQuantity(), 0) + " at ~" + Format::number(price));
    }
    saveStatus(true);
}

// Alpaca's clock knows half days (13:00 closes): while the market is open, its next close is today's
void
LiveTrader::noteTodaysClose(const json& marketClock)
{
    if (!marketClock.value("known", false) || !marketClock.value("is_open", false))
        return;
    std::time_t close = MarketTime::parseUtc(marketClock.value("next_close_utc", std::string()));
    if (close > 0)
        todaysCloseMinute = MarketTime::minuteOfDay(MarketTime::toNewYorkTime(close));
}

// 23/5: a weekend or holiday comes after today if the next regular open is more than a day away (on a Friday,
// Monday's). Without Alpaca's clock: Fridays.
void
LiveTrader::noteBreakAhead(const json& marketClock)
{
    if (!aroundTheClock)
        return;
    std::string today = MarketTime::datePart(MarketTime::toNewYorkTime(std::time(nullptr)));
    std::time_t nextOpen = MarketTime::parseUtc(marketClock.value("next_open_utc", std::string()));
    if (!marketClock.value("known", false) || nextOpen <= 0)
    {
        breakAfterToday = MarketTime::dayOfWeek(today) == FRIDAY;
        return;
    }
    std::string nextOpenDay = MarketTime::datePart(MarketTime::toNewYorkTime(nextOpen));
    breakAfterToday = MarketTime::parseDate(nextOpenDay) - MarketTime::parseDate(today) > ONE_DAY;
}

std::optional<Order>
LiveTrader::protectWithoutBrackets(const StockLane& lane, const MarketCondition& bar, float held)
{
    if (!aroundTheClock || held == 0)
        return std::nullopt;
    if (session->broker().hasPendingOrder(bar.Ticker))
        return std::nullopt;   // an exit (or entry) is still working: don't pile another on
    double entry = session->account().position(bar.Ticker, bar.Close).averagePrice;
    if (entry <= 0)
        return std::nullopt;
    double change = (bar.Close / entry - 1) * PERCENT * (held > 0 ? 1 : -1);   // the position's gain, percent
    bool stopped = lane.stopLossPercent() > 0 && change <= -lane.stopLossPercent();
    bool target = lane.takeProfitPercent() > 0 && change >= lane.takeProfitPercent();
    if (!stopped && !target)
        return std::nullopt;
    Order exit = DayEnd::closingOrder(bar.Ticker, held, bar.Close);
    exit.setStrategy(stopped ? STOP_LOSS_STRATEGY : TAKE_PROFIT_STRATEGY);
    return exit;
}

// ---------- Each bar ----------

void
LiveTrader::onBar(const MarketCondition& bar)
{
    auto found = laneByTicker.find(bar.Ticker);
    if (found == laneByTicker.end())
        return;   // not one of ours
    StockLane& lane = *found->second;
    std::lock_guard<std::mutex> trading(tradingLock);

    OutputCapture notes;   // orders sent, rejections, strategy notes: listed under the table
    session->beforeDecision(bar);

    auto started = std::chrono::steady_clock::now();
    lane.addBar(bar);                                                         // 1. the new price
    float held = oms.heldQuantity(bar.Ticker);
    std::optional<Order> order = lane.decide(held);                           // 2. the strategies vote
    DayEnd::Phase phase = closesToday() ? dayEnd.phaseOfBar(bar.DateTime, todaysCloseMinute)
                                        : DayEnd::Phase::Trading;             //    (23/5: held overnight)
    if (phase == DayEnd::Phase::Close)                                        //    (near the close: flat)
        order = closeForTheDay(bar.Ticker, held, bar.Close, MarketTime::datePart(bar.DateTime));
    else if (!order)
        order = protectWithoutBrackets(lane, bar, held);                      //    (23/5: our own stops)
    else if (order)
    {
        order = lane.size(*order, sizingContext(bar.Ticker, held));           // 3. the risk engine sizes it
        if (order && phase == DayEnd::Phase::NoNewEntries && DayEnd::opensOrAdds(*order, held))
            order.reset();                                                    //    (no new positions near the close)
    }
    if (order)
    {
        sendOrder(lane, *order);                                              // 4. risk checks, then the broker
    }
    double decisionMs = millisecondsSince(started);

    session->afterDecision();
    updateBook(lane, bar);                                                    // 5. positions and P&L
    addToReport(lane, bar, decisionMs, notes.release());                      // 6. the minute's table
}

void
LiveTrader::sendOrder(const StockLane& lane, Order& order)
{
    oms.setMarketData(lane.getMarketData());   // the risk checks compare the order with this stock's last close
    oms.sendOrder(order);
}

// Catch up with fills the broker made itself (stop loss / take profit) and value the position. Several stocks
// report each minute; the P&L book records equity once per minute.
void
LiveTrader::updateBook(const StockLane& lane, const MarketCondition& bar)
{
    oms.setMarketData(lane.getMarketData());
    oms.syncPosition(bar.Ticker);
    tracker.markPrice(bar.Ticker, bar.Close);
    lastPrices[bar.Ticker] = bar.Close;
    if (bar.DateTime != lastEquityMinute)
    {
        tracker.recordEquity();
        if (ledger)
            ledger->recordPnl(bar.DateTime, lastPrices);
        lastEquityMinute = bar.DateTime;
    }
}

void
LiveTrader::addToReport(const StockLane& lane, const MarketCondition& bar, double decisionMs, const std::string& notes)
{
    MinuteReport::StockRow row;
    row.price = bar.Close;
    row.strategies = lane.decisionLevels();
    row.position = session->account().position(bar.Ticker, bar.Close);
    capital.update(bar.Ticker, row.position.quantity, bar.Close, bar.DateTime);
    row.decisionMs = decisionMs;
    AccountSnapshot account = session->account().account();
    if (account.available)
    {
        equityStats.update(account.equity, bar.DateTime);
        if (startingEquity <= 0)
            startingEquity = account.equity;
    }
    savedPositions[bar.Ticker] = row.position.toJson();
    lastAccount = account;
    savePerformance(false);

    if (writesStatus())
    {
        status.updateStock(bar.Ticker, bar.DateTime, bar.Close, row.strategies, row.position, decisionMs);
        std::istringstream noteLines(notes);
        for (std::string line; std::getline(noteLines, line);)
            if (!line.empty())
                status.addEvent(bar.DateTime, bar.Ticker, line);
        status.setAccount(account);
        if (account.available)
            status.recordEquity(*store, bar.DateTime, account.equity);
        saveStatus(false);
    }

    std::lock_guard<std::mutex> guard(reportLock);
    report->addRow(bar, row, screen());
    report->setAccount(account, session->account().headerNote());
    std::istringstream lines(notes);
    for (std::string line; std::getline(lines, line);)
        if (!line.empty())
            report->addEvent(bar.Ticker, line);
    if (report->isComplete())
        report->print(screen());
}

// data/<records>/performance.json: our estimate, the broker's figures and every position. At most once a
// second while running (unless `now`), so a fast backtest isn't held up writing the same file
void
LiveTrader::savePerformance(bool now)
{
    auto time = std::chrono::steady_clock::now();
    if (!now && time - lastPerformanceSave < PERFORMANCE_SAVE_INTERVAL)
        return;
    lastPerformanceSave = time;
    if (!store)
        return;
    json performance = {{"estimate", PerformanceTracker::toJson(tracker.summary())},
                        {"account", {{"equity", lastAccount.equity}, {"today_pnl", lastAccount.todayPnL()},
                                     {"cash", lastAccount.cash}}},
                        {"positions", savedPositions}};
    store->savePerformance(performance);
}

// What the risk engine needs to size an order for this stock
RiskEngine::SizingContext
LiveTrader::sizingContext(const std::string& ticker, float held)
{
    RiskEngine::SizingContext context;
    context.equity = session->account().account().equity;
    context.heldQuantity = held;
    context.otherPositionsValue = capital.current() - capital.valueOf(ticker);
    context.closedTradeReturns = &tracker.closedTradeReturns(ticker);
    return context;
}

void
LiveTrader::collectResult()
{
    AccountSnapshot account = session->account().account();
    result.startingEquity = startingEquity;
    result.endingEquity = account.available ? account.equity : startingEquity;
    result.maxDrawdown = equityStats.maxDrawdown();
    result.sharpe = equityStats.sharpe();
    result.mostCapitalInUse = capital.peak();
    result.fills = session->fills();
    result.days = equityStats.days();
}
