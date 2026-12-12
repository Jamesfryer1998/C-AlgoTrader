#pragma once

#include <random>
#include <string>
#include <vector>
#include "FourAmSettings.hpp"
#include "../backtest/TradingCosts.hpp"
#include "../morning/MorningBacktest.hpp"
#include "../overnight/OvernightBacktest.hpp"
#include "../pairs/PriceMatrix.hpp"

/**
 * FourAmBacktest
 *
 * One trading day of one variant at a time, on equal slices of the account (equity / stocks traded). For each
 * stock: the jump is the price `jumpMinute` into the pre-market against the night's last price. A jump of at
 * least the threshold is faded (sold short after a rise, bought after a fall) or followed, in at that price
 * (pre-market costs) and out at the variant's pre-market time (pre-market costs) or the 09:30 open (day costs).
 *
 * Its control makes as many trades, on the same sides at the same times, on random stocks from the list that
 * had those prices.
 */
class FourAmBacktest
{
    public:
        static inline const std::string CHOSEN = "rule";
        using BarsBySymbol = OvernightBacktest::BarsBySymbol;

        FourAmBacktest(const FourAmSettings& settings, const PriceMatrix& prices, const TradingCosts& costs);

        // overnight_app's stocks and night hours
        std::vector<size_t> universe(size_t day) const;
        void nightTimes(const std::string& date, std::time_t& from, std::time_t& to) const;

        // Day index `day` of `variant`: night is the night before it, preMarket its 04:00-09:30 bars. Returns the
        // P&L and adds each trade to line.stockDays. The rule (control false) fills `sides`; its control copies them.
        double day(const FourAmSettings::Variant& variant, const std::vector<size_t>& rows, const BarsBySymbol& night,
                   const BarsBySymbol& preMarket, size_t day, double equity, bool control, std::vector<int>& sides,
                   MorningBacktest::Line& line);

        // The stock's jump into the pre-market (0.01 = 1%), or 0 without both prices
        double jump(const std::string& symbol, const BarsBySymbol& night, const BarsBySymbol& preMarket) const;

    private:
        struct Fill
        {
            double entry = 0, exit = 0;
            double slippageOut = 0;   // percent (the entry always pays the pre-market's)
        };
        bool fill(const FourAmSettings::Variant& variant, size_t row, const BarsBySymbol& preMarket, size_t day,
                  Fill& trade) const;
        double atJump(const BarsBySymbol& preMarket, const std::string& symbol) const;
        StockDay trade(size_t row, size_t day, int side, double slice, const Fill& fill) const;

        const FourAmSettings& settings;
        const PriceMatrix& prices;
        const TradingCosts& costs;
        OvernightBacktest market;
        std::mt19937 random;
};
