#pragma once

#include <chrono>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <nlohmann/json.hpp>
#include "AlpacaClient.hpp"

using json = nlohmann::json;

/**
 * FillLedger
 *
 * This trader's own P&L, from what Alpaca actually filled and nothing else. The Alpaca account is shared with
 * other projects, so its equity isn't ours; and the OMS counts an order as filled when it's sent, which an
 * unfilled night limit order or a refused exit makes wrong.
 *
 * Every poll_seconds it lists the account's orders from the last lookback_days (nested, so a bracket's stop
 * loss and take profit come with their entry), keeps those whose client order id is ours ("algo-"), and records
 * each new fill (an order's filled quantity growing) in fills.csv, once. From the fills it keeps an average-cost
 * book per stock: what's held, at what average price, and the P&L realised by selling (or buying back). Each
 * minute recordPnl marks what's held at the last prices and appends the realised, unrealised and total P&L to
 * pnl.csv, which the dashboard shows (from its RESET P&L point).
 *
 * The first time it runs (no fills.csv yet) it starts from then (fills_since.txt): earlier orders are ignored.
 * Config "pnl": "poll_seconds" (default 60), "lookback_days" (default 7). Live trading on Alpaca only.
 */
class FillLedger
{
    public:
        static inline const std::string FILLS_FILE = "fills.csv";
        static inline const std::string PNL_FILE = "pnl.csv";
        static inline const std::string SINCE_FILE = "fills_since.txt";

        struct Holding
        {
            double quantity = 0;   // + long, - short
            double average = 0;    // average price paid (or sold at, short)
        };

        // tradingUrl: Alpaca's trading API; recordsFolder: where fills.csv and pnl.csv go (data/live/)
        FillLedger(const json& config, const std::string& tradingUrl, const std::string& recordsFolder,
                   std::shared_ptr<AlpacaClient> client = nullptr);

        // Ask Alpaca for new fills if poll_seconds have passed (or `now`). Main thread.
        void pollIfDue(bool now = false);

        // One page of GET /v2/orders (newest first): records each new fill of our orders. Public for tests.
        // Returns how many orders the page held (a full page means there are older ones to ask for).
        size_t addOrders(const json& orders);

        // Append this minute's P&L to pnl.csv, what's held marked at lastPrices (a stock without a price is
        // marked at its average: no unrealised P&L). Once a minute; any thread.
        void recordPnl(const std::string& newYorkTime, const std::map<std::string, double>& lastPrices);

        double realised() const;
        double unrealised(const std::map<std::string, double>& lastPrices) const;
        std::map<std::string, Holding> holdings() const;

    private:
        struct Fill
        {
            std::string time;            // New York, "YYYY-MM-DD HH:MM:SS"
            std::string orderId, clientOrderId, ticker;
            bool buy = true;
            double quantity = 0, price = 0;
        };
        struct Seen
        {
            double quantity = 0, notional = 0;   // of an order, already recorded
        };

        void addOrder(const json& order, const std::string& clientOrderId, std::vector<Fill>& found);
        void apply(const Fill& fill);
        void save(const Fill& fill) const;
        void load();
        std::string ordersUrl(const std::string& until) const;
        double unrealisedLocked(const std::map<std::string, double>& lastPrices) const;

        std::shared_ptr<AlpacaClient> client;
        std::string tradingUrl;
        std::string fillsPath, pnlPath;
        std::chrono::seconds pollEvery;
        int lookbackDays;
        std::time_t since = 0;                        // orders submitted before this are someone else's past
        std::chrono::steady_clock::time_point lastPoll;
        bool polledOnce = false;

        mutable std::mutex lock;                      // polled on the main thread, marked on the feed's
        std::map<std::string, Seen> seen;             // order id -> what's recorded of it
        std::map<std::string, Holding> book;          // ticker -> what's held
        double realisedPnl = 0;
        std::string lastPnlMinute;
};
