#pragma once

#include <random>
#include <string>
#include <vector>
#include "NightSignalsSettings.hpp"
#include "../backtest/TradingCosts.hpp"
#include "../morning/MorningBacktest.hpp"
#include "../overnight/OvernightBacktest.hpp"
#include "../pairs/PriceMatrix.hpp"

/**
 * NightSignalsBacktest
 *
 * One trading day of one variant at a time. Every trade closes on that day (the morning of the night it held
 * through, or that afternoon), on an equal slice of the account (equity / stocks traded), so all variants are
 * compared over the same days:
 *
 *   night_move       in at today's 09:30 open, out at 10:30 or the 16:00 close: day costs both ways
 *   close_sell_off,  in at yesterday's 16:00 close, out at today's 09:30 open (day costs) or the night's last
 *   day_loser        price (night costs out)
 *
 * Its control makes as many trades, on the same sides with the same entry and exit times, on random stocks
 * from the list that had those prices.
 */
class NightSignalsBacktest
{
    public:
        static inline const std::string CHOSEN = "rule";
        using BarsBySymbol = OvernightBacktest::BarsBySymbol;

        // What's known on the day trades close: the night before it, its own regular minutes and yesterday's
        struct Market
        {
            const BarsBySymbol& night;
            const BarsBySymbol& today;
            const BarsBySymbol& yesterday;
        };

        NightSignalsBacktest(const NightSignalsSettings& settings, const PriceMatrix& prices, const TradingCosts& costs);

        // The stocks traded: overnight_app's (the most traded as of day index `day`, then the funds)
        std::vector<size_t> universe(size_t day) const;
        void nightTimes(const std::string& date, std::time_t& from, std::time_t& to) const;

        // Day index `day` (>= 1) of `variant` on the stocks in `rows`: returns the P&L and adds each trade to
        // line.stockDays. The rule (control false) fills `sides` with its trades' sides; its control copies them.
        double day(const NightSignalsSettings::Variant& variant, const std::vector<size_t>& rows, const Market& market,
                   size_t day, double equity, bool control, std::vector<int>& sides, MorningBacktest::Line& line);

        // The close of the last bar that starts before `minute` (minutes since midnight, New York), at or after
        // `fromMinute`: the price at that time. 0 if there's none.
        static double priceBefore(const std::vector<IntradayBar>& bars, int minute, int fromMinute);

        // Its side (+1 long, -1 short) if `variant` trades the stock in `row` today, else 0
        int signal(const NightSignalsSettings::Variant& variant, size_t row, const Market& market, size_t day) const;

    private:
        struct Fill
        {
            double entry = 0, exit = 0;
            double slippageIn = 0, slippageOut = 0;   // percent
        };

        // The prices the trade would get, or false if one is missing
        bool fill(const NightSignalsSettings::Variant& variant, size_t row, const Market& market, size_t day,
                  Fill& prices) const;
        double nightEnd(const Market& market, const std::string& symbol) const;
        StockDay trade(size_t row, size_t day, int side, double slice, const Fill& fill) const;

        const NightSignalsSettings& settings;
        const PriceMatrix& prices;
        const TradingCosts& costs;
        OvernightBacktest market;   // the stocks and the night's hours, as overnight_app has them
        std::mt19937 random;
};
