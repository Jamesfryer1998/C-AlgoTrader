#pragma once

#include <atomic>
#include <ctime>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <nlohmann/json.hpp>
#include "AlpacaClient.hpp"
#include "../data_access/BarFeed.hpp"

using json = nlohmann::json;

/**
 * OvernightQuoteBars
 *
 * 1-minute bars for the night session (20:00 to 04:00 New York), when the free IEX stream has nothing: Alpaca's
 * free "overnight" feed has real-time quotes (its trades are 15 minutes late), so every poll_seconds the latest
 * quote of each stock is asked for, and its mid price ((bid + ask) / 2) makes the bar: the minute's first mid is
 * its open, the last its close, volume 0 (quotes aren't trades). A minute's bar goes to onBar once the next
 * minute's first quote arrives.
 *
 * A quote older than QUOTE_FRESH_SECONDS (the stock isn't quoting: a holiday, or a quiet stock) makes nothing.
 * Config "around_the_clock": "overnight_feed" (default "overnight"), "quote_poll_seconds" (default 10).
 */
class OvernightQuoteBars
{
    public:
        OvernightQuoteBars(const json& config, const std::vector<std::string>& tickers,
                           std::shared_ptr<AlpacaClient> client = nullptr);
        ~OvernightQuoteBars();

        // Poll on its own thread while it's night; bars go to onBar
        void start(BarFeed::BarHandler onBar);
        void stop();

        // Is `utc` in the night session (20:00 to 04:00 New York, on a weekday night)?
        static bool isNight(std::time_t utc);

        // One reply from /v2/stocks/quotes/latest, received at `now`: each fresh quote's mid added to its minute,
        // any minute it completes handed to onBar. Public so it can be tested without Alpaca.
        void addQuotes(const json& reply, std::time_t now, const BarFeed::BarHandler& onBar);

        std::string describe() const;

    private:
        struct Minute
        {
            std::string time;      // "YYYY-MM-DD HH:MM:00", New York
            float open = 0, close = 0;
        };

        void poll();
        std::string quotesUrl() const;

        std::shared_ptr<AlpacaClient> client;
        std::vector<std::string> tickers;
        std::string dataUrl;
        std::string feed;
        std::chrono::seconds pollEvery;
        std::map<std::string, Minute> building;   // ticker -> the minute being built
        BarFeed::BarHandler barCallback;
        std::thread worker;
        std::atomic<bool> running{false};
};
