#include "FourAmBacktest.hpp"

#include <cmath>
#include "../night_signals/NightSignalsBacktest.hpp"

namespace
{
    const double PERCENT = 100.0;
    const int LONG = 1, SHORT = -1;
}

FourAmBacktest::FourAmBacktest(const FourAmSettings& settings, const PriceMatrix& prices, const TradingCosts& costs)
    : settings(settings), prices(prices), costs(costs), market(settings.market, prices, costs),
      random(settings.market.randomSeed)
{
}

std::vector<size_t>
FourAmBacktest::universe(size_t day) const
{
    return market.universe(day);
}

void
FourAmBacktest::nightTimes(const std::string& date, std::time_t& from, std::time_t& to) const
{
    market.nightTimes(date, from, to);
}

double
FourAmBacktest::atJump(const BarsBySymbol& preMarket, const std::string& symbol) const
{
    auto found = preMarket.find(symbol);
    if (found == preMarket.end())
        return 0;
    return NightSignalsBacktest::priceBefore(found->second, settings.jumpMinute, settings.preMarketStartMinute);
}

double
FourAmBacktest::jump(const std::string& symbol, const BarsBySymbol& night, const BarsBySymbol& preMarket) const
{
    auto found = night.find(symbol);
    if (found == night.end() || found->second.size() < static_cast<size_t>(settings.market.minBars))
        return 0;
    double nightEnd = found->second.back().close;
    double afterFour = atJump(preMarket, symbol);
    return nightEnd > 0 && afterFour > 0 ? afterFour / nightEnd - 1 : 0;
}

bool
FourAmBacktest::fill(const FourAmSettings::Variant& variant, size_t row, const BarsBySymbol& preMarket, size_t day,
                     Fill& trade) const
{
    const std::string& symbol = prices.symbols[row];
    trade = {atJump(preMarket, symbol), 0, settings.preMarketSlippagePercent};
    if (variant.exitAtTheOpen)
    {
        trade.exit = prices.open[row][day];
        trade.slippageOut = settings.market.daySlippagePercent;
    }
    else if (auto found = preMarket.find(symbol); found != preMarket.end())
        trade.exit = NightSignalsBacktest::priceBefore(found->second, variant.exitMinute, settings.jumpMinute);
    return trade.entry > 0 && trade.exit > 0;
}

double
FourAmBacktest::day(const FourAmSettings::Variant& variant, const std::vector<size_t>& rows, const BarsBySymbol& night,
                    const BarsBySymbol& preMarket, size_t day, double equity, bool control, std::vector<int>& sides,
                    MorningBacktest::Line& line)
{
    if (rows.empty() || equity <= 0)
        return 0;
    double slice = equity / static_cast<double>(rows.size());
    double threshold = variant.thresholdPercent / PERCENT;
    double pnl = 0;
    Fill prices{};

    if (!control)
    {
        sides.clear();
        for (size_t row : rows)
        {
            double moved = jump(this->prices.symbols[row], night, preMarket);
            if (std::abs(moved) < threshold || moved == 0 || !fill(variant, row, preMarket, day, prices))
                continue;
            int direction = moved > 0 ? LONG : SHORT;
            int side = variant.fade ? -direction : direction;
            StockDay made = trade(row, day, side, slice, prices);
            pnl += made.netPnl;
            line.stockDays.push_back(made);
            sides.push_back(side);
        }
        return pnl;
    }

    std::vector<size_t> priced;
    for (size_t row : rows)
        if (fill(variant, row, preMarket, day, prices))
            priced.push_back(row);
    if (priced.empty())
        return 0;
    std::uniform_int_distribution<size_t> pick(0, priced.size() - 1);
    for (int side : sides)
    {
        size_t row = priced[pick(random)];
        fill(variant, row, preMarket, day, prices);
        StockDay made = trade(row, day, side, slice, prices);
        pnl += made.netPnl;
        line.stockDays.push_back(made);
    }
    return pnl;
}

StockDay
FourAmBacktest::trade(size_t row, size_t day, int side, double slice, const Fill& fill) const
{
    double shares = slice / fill.entry;
    double sold = side == LONG ? fill.exit : fill.entry;
    StockDay made;
    made.symbol = prices.symbols[row];
    made.day = prices.days[day];
    made.trades = 1;
    made.grossPnl = side * shares * (fill.exit - fill.entry);
    made.costs = shares * (fill.entry * settings.preMarketSlippagePercent + fill.exit * fill.slippageOut) / PERCENT
                 + costs.regulatoryFees.onSale(shares, sold);
    made.netPnl = made.grossPnl - made.costs;
    made.wins = made.netPnl > 0 ? 1 : 0;
    return made;
}
