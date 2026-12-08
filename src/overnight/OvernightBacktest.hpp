#pragma once

#include <ctime>
#include <map>
#include <random>
#include <string>
#include <vector>
#include "OvernightSettings.hpp"
#include "../backtest/TradingCosts.hpp"
#include "../data_access/IntradayBar.hpp"
#include "../morning/MorningBacktest.hpp"
#include "../pairs/PriceMatrix.hpp"

/**
 * OvernightBacktest
 *
 * One trading day of one variant at a time, on equal slices of the account (equity / stocks traded):
 *
 *   a session held    each stock bought at the session's start and sold at its end: the night (its first bar's
 *                     open to its last bar's close), 16:00 to the next 09:30, or 09:30 to 16:00. Its control
 *                     flips a coin for each stock's side, so a session that only drifts with the market shows up
 *                     as no better than chance.
 *   a live rule       RSI or MEANREV, worked out the way the live strategies do, on each stock's bars that
 *                     night: long only (shorting overnight isn't on offer), filled at the next bar's open, out
 *                     on the rule's exit, the stop or target, or at the night's last bar. Its control makes the
 *                     same number of trades, held as long, on random stocks, in at random bars of the same night.
 *
 * Night fills lose the night's slippage, day fills the day's, and every sale pays the regulatory fees.
 */
class OvernightBacktest
{
    public:
        static inline const std::string CHOSEN = "rule";
        using BarsBySymbol = std::map<std::string, std::vector<IntradayBar>>;

        // One of a rule's trades, for its random copy: minutes into the night it went in, and how long it was held
        struct Entry
        {
            int minute = 0;
            int holdMinutes = 0;
        };

        // costs: the regulatory fees (slippage comes from the settings, by night and by day)
        OvernightBacktest(const OvernightSettings& settings, const PriceMatrix& prices, const TradingCosts& costs);

        // The stocks traded: the most traded over the formation days before day index `day`, then the funds
        std::vector<size_t> universe(size_t day) const;

        // The night that ends on the morning of `date`, as UTC times: from (inclusive) to (exclusive)
        void nightTimes(const std::string& date, std::time_t& from, std::time_t& to) const;

        // One trading day (index `day`) of `variant` on the stocks in `rows`, with `night` the bars of the night
        // before it. Returns the P&L and adds each trade to line.stockDays. A rule (control false) fills
        // `entries` with its trades; its control (true) copies them.
        double day(const OvernightSettings::Variant& variant, const std::vector<size_t>& rows, const BarsBySymbol& night,
                   size_t day, double equity, bool control, std::vector<Entry>& entries, MorningBacktest::Line& line);

        // Minutes since the night began, of a bar's New York time, for the night ending on the morning of `date`
        int minutesIntoNight(const std::string& barTime, const std::string& date) const;

        // The live strategies' formulas (strategy_engine/RSI.hpp, MEANREV.hpp) over closes[0, end)
        static double rsi(const std::vector<double>& closes, size_t end, int period);
        static double zScore(const std::vector<double>& closes, size_t end, int averagePeriod, int lookbackPeriod);

    private:
        double heldSession(const OvernightSettings::Variant& variant, const std::vector<size_t>& rows,
                           const BarsBySymbol& night, size_t day, double slice, bool control, MorningBacktest::Line& line);
        double ruleNight(const OvernightSettings::Variant& variant, const std::string& symbol,
                         const std::vector<IntradayBar>& bars, const std::string& date, double slice,
                         std::vector<Entry>& entries, MorningBacktest::Line& line) const;
        double randomCopies(const std::vector<size_t>& rows, const BarsBySymbol& night, const std::string& date,
                            double slice, const std::vector<Entry>& entries, MorningBacktest::Line& line);

        // Is it time to sell? The rule's exit, or the stop or target on the entry
        bool exits(const OvernightSettings::Variant& variant, const std::vector<double>& closes, size_t end,
                   double entry) const;
        bool enters(const OvernightSettings::Variant& variant, const std::vector<double>& closes, size_t end) const;

        // A stock's bars that night, if it traded enough to be traded (else nullptr)
        const std::vector<IntradayBar>* tradable(const BarsBySymbol& night, const std::string& symbol) const;

        // One round trip of `slice` dollars: side +1 long, -1 short
        StockDay trade(const std::string& symbol, const std::string& date, int side, double slice, double entry,
                       double exit, double slippagePercent) const;

        const OvernightSettings& settings;
        const PriceMatrix& prices;
        const TradingCosts& costs;
        std::mt19937 random;
};
