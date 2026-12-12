#include "OvernightQuoteBars.hpp"

#include <iostream>
#include "AlpacaApi.hpp"
#include "../util/MarketTime.hpp"

namespace
{
    const std::string AROUND_THE_CLOCK = "around_the_clock";
    const std::string OVERNIGHT_FEED = "overnight_feed";
    const std::string QUOTE_POLL_SECONDS = "quote_poll_seconds";
    const std::string DEFAULT_FEED = "overnight";
    const int DEFAULT_POLL_SECONDS = 10;

    const std::string QUOTES_PATH = "quotes/latest";
    const std::string QUOTES = "quotes", BID = "bp", ASK = "ap", TIME = "t";
    const std::string MINUTE_INTERVAL = "1m";              // MarketCondition's name for a 1-minute bar
    const std::time_t QUOTE_FRESH_SECONDS = 120;
    const int NO_VOLUME = 0;

    const int NIGHT_START = 20 * 60, NIGHT_END = 4 * 60;   // New York, minutes since midnight
    const int SUNDAY = 0, FRIDAY = 5;
    const size_t MINUTE_LENGTH = 16;                       // "YYYY-MM-DD HH:MM"
    const std::string ZERO_SECONDS = ":00";

    // How long the worker sleeps between looks at the clock, so stop() never waits long
    const std::chrono::milliseconds NAP{200};
}

OvernightQuoteBars::OvernightQuoteBars(const json& config, const std::vector<std::string>& tickers,
                                       std::shared_ptr<AlpacaClient> client)
    : client(client ? client : std::make_shared<AlpacaClient>()), tickers(tickers)
{
    json alpaca = config.value("alpaca", json::object());
    dataUrl = alpaca.value("data_url", AlpacaApi::DATA_URL);
    json settings = config.value(AROUND_THE_CLOCK, json::object());
    feed = settings.value(OVERNIGHT_FEED, DEFAULT_FEED);
    pollEvery = std::chrono::seconds(settings.value(QUOTE_POLL_SECONDS, DEFAULT_POLL_SECONDS));
}

OvernightQuoteBars::~OvernightQuoteBars()
{
    stop();
}

bool
OvernightQuoteBars::isNight(std::time_t utc)
{
    std::string newYork = MarketTime::toNewYorkTime(utc);
    int minute = MarketTime::minuteOfDay(newYork);
    int weekday = MarketTime::dayOfWeek(MarketTime::datePart(newYork));
    if (minute >= NIGHT_START)
        return weekday >= SUNDAY && weekday < FRIDAY;      // Sunday to Thursday evenings
    if (minute < NIGHT_END)
        return weekday > SUNDAY && weekday <= FRIDAY;      // Monday to Friday mornings
    return false;
}

std::string
OvernightQuoteBars::quotesUrl() const
{
    std::string symbols;
    for (const auto& ticker : tickers)
        symbols += (symbols.empty() ? "" : ",") + ticker;
    return dataUrl + AlpacaApi::STOCKS_PATH + QUOTES_PATH + "?symbols=" + symbols + "&feed=" + feed;
}

void
OvernightQuoteBars::addQuotes(const json& reply, std::time_t now, const BarFeed::BarHandler& onBar)
{
    if (!reply.is_object() || !reply.contains(QUOTES) || !reply[QUOTES].is_object())
        return;
    for (const auto& [ticker, quote] : reply[QUOTES].items())
    {
        std::time_t quoted = MarketTime::parseUtc(quote.value(TIME, std::string()));
        float bid = quote.value(BID, 0.0f), ask = quote.value(ASK, 0.0f);
        if (quoted < 0 || now - quoted > QUOTE_FRESH_SECONDS || bid <= 0 || ask <= 0)
            continue;
        float mid = (bid + ask) / 2;
        std::string minute = MarketTime::toNewYorkTime(now).substr(0, MINUTE_LENGTH) + ZERO_SECONDS;

        auto found = building.find(ticker);
        if (found != building.end() && found->second.time != minute)
        {
            const Minute& done = found->second;
            onBar(MarketCondition(done.time, ticker, done.open, done.close, NO_VOLUME, MINUTE_INTERVAL));
            building.erase(found);
            found = building.end();
        }
        if (found == building.end())
            building[ticker] = {minute, mid, mid};
        else
            found->second.close = mid;
    }
}

void
OvernightQuoteBars::start(BarFeed::BarHandler onBar)
{
    barCallback = std::move(onBar);
    running = true;
    worker = std::thread([this] { poll(); });
}

void
OvernightQuoteBars::stop()
{
    running = false;
    if (worker.joinable())
        worker.join();
}

void
OvernightQuoteBars::poll()
{
    auto nextPoll = std::chrono::steady_clock::now();
    while (running)
    {
        std::this_thread::sleep_for(NAP);
        if (std::chrono::steady_clock::now() < nextPoll)
            continue;
        nextPoll += pollEvery;
        std::time_t now = std::time(nullptr);
        if (!isNight(now))
        {
            building.clear();   // a new night starts fresh
            continue;
        }
        HttpResult reply = client->get(quotesUrl());
        if (reply.ok())
            addQuotes(reply.body, now, barCallback);
        else
            std::cerr << "WARNING - Could not get the overnight quotes (" << reply.status << "): " << reply.error
                      << std::endl;
    }
}

std::string
OvernightQuoteBars::describe() const
{
    return "20:00-04:00 New York: 1-minute bars from Alpaca's " + feed + " quotes (mid prices, every "
           + std::to_string(pollEvery.count()) + "s)";
}
