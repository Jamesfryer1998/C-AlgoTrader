#include "NightSignalsBacktest.hpp"

#include <cmath>
#include "../util/MarketTime.hpp"

namespace
{
    const double PERCENT = 100.0;
    const int LONG = 1, SHORT = -1, NONE = 0;
}

NightSignalsBacktest::NightSignalsBacktest(const NightSignalsSettings& settings, const PriceMatrix& prices,
                                           const TradingCosts& costs)
    : settings(settings), prices(prices), costs(costs), market(settings.market, prices, costs),
      random(settings.market.randomSeed)
{
}

std::vector<size_t>
NightSignalsBacktest::universe(size_t day) const
{
    return market.universe(day);
}

void
NightSignalsBacktest::nightTimes(const std::string& date, std::time_t& from, std::time_t& to) const
{
    market.nightTimes(date, from, to);
}

double
NightSignalsBacktest::priceBefore(const std::vector<IntradayBar>& bars, int minute, int fromMinute)
{
    double price = 0;
    for (const auto& bar : bars)
    {
        int starts = MarketTime::minuteOfDay(bar.time);
        if (starts >= fromMinute && starts < minute)
            price = bar.close;
    }
    return price;
}

double
NightSignalsBacktest::nightEnd(const Market& session, const std::string& symbol) const
{
    auto found = session.night.find(symbol);
    if (found == session.night.end() || found->second.size() < static_cast<size_t>(settings.market.minBars))
        return 0;
    return found->second.back().close;
}

int
NightSignalsBacktest::signal(const NightSignalsSettings::Variant& variant, size_t row, const Market& session,
                             size_t day) const
{
    if (day == 0)
        return NONE;
    const std::string& symbol = prices.symbols[row];
    double yesterdaysClose = prices.close[row][day - 1];
    if (yesterdaysClose <= 0)
        return NONE;
    double threshold = variant.thresholdPercent / PERCENT;

    if (variant.signal == NightSignalsSettings::Signal::NightMove)
    {
        double night = nightEnd(session, symbol);
        double move = night > 0 ? night / yesterdaysClose - 1 : 0;
        if (std::abs(move) < threshold || night <= 0)
            return NONE;
        int direction = move > 0 ? LONG : SHORT;
        return variant.follow ? direction : -direction;
    }
    if (variant.signal == NightSignalsSettings::Signal::CloseSellOff)
    {
        auto found = session.yesterday.find(symbol);
        if (found == session.yesterday.end())
            return NONE;
        double lastHourStart = priceBefore(found->second, settings.lastHourStartMinute, MarketTime::OPEN_MINUTE);
        return lastHourStart > 0 && yesterdaysClose / lastHourStart - 1 <= -threshold ? LONG : NONE;
    }
    double yesterdaysOpen = prices.open[row][day - 1];
    return yesterdaysOpen > 0 && yesterdaysClose / yesterdaysOpen - 1 <= -threshold ? LONG : NONE;
}

bool
NightSignalsBacktest::fill(const NightSignalsSettings::Variant& variant, size_t row, const Market& session,
                           size_t day, Fill& trade) const
{
    double daySlippage = settings.market.daySlippagePercent;
    trade = {0, 0, daySlippage, daySlippage};
    const std::string& symbol = prices.symbols[row];
    if (variant.entersAtTheOpen())
        trade.entry = prices.open[row][day];
    else if (day > 0)
        trade.entry = prices.close[row][day - 1];

    switch (variant.exit)
    {
        case NightSignalsSettings::Exit::FirstHour:
        {
            auto found = session.today.find(symbol);
            if (found != session.today.end())
                trade.exit = priceBefore(found->second, settings.firstHourEndMinute, MarketTime::OPEN_MINUTE);
            break;
        }
        case NightSignalsSettings::Exit::DayClose:
            trade.exit = prices.close[row][day];
            break;
        case NightSignalsSettings::Exit::NextOpen:
            trade.exit = prices.open[row][day];
            break;
        case NightSignalsSettings::Exit::NightEnd:
            trade.exit = nightEnd(session, symbol);
            trade.slippageOut = settings.market.nightSlippagePercent;
            break;
    }
    return trade.entry > 0 && trade.exit > 0;
}

double
NightSignalsBacktest::day(const NightSignalsSettings::Variant& variant, const std::vector<size_t>& rows,
                          const Market& session, size_t day, double equity, bool control, std::vector<int>& sides,
                          MorningBacktest::Line& line)
{
    if (rows.empty() || equity <= 0 || day == 0)
        return 0;
    double slice = equity / static_cast<double>(rows.size());
    double pnl = 0;
    Fill prices{};

    if (!control)
    {
        sides.clear();
        for (size_t row : rows)
        {
            int side = signal(variant, row, session, day);
            if (side == NONE || !fill(variant, row, session, day, prices))
                continue;
            StockDay made = trade(row, day, side, slice, prices);
            pnl += made.netPnl;
            line.stockDays.push_back(made);
            sides.push_back(side);
        }
        return pnl;
    }

    std::vector<size_t> priced;   // the stocks with today's entry and exit prices
    for (size_t row : rows)
        if (fill(variant, row, session, day, prices))
            priced.push_back(row);
    if (priced.empty())
        return 0;
    std::uniform_int_distribution<size_t> pick(0, priced.size() - 1);
    for (int side : sides)
    {
        size_t row = priced[pick(random)];
        fill(variant, row, session, day, prices);
        StockDay made = trade(row, day, side, slice, prices);
        pnl += made.netPnl;
        line.stockDays.push_back(made);
    }
    return pnl;
}

StockDay
NightSignalsBacktest::trade(size_t row, size_t day, int side, double slice, const Fill& fill) const
{
    double shares = slice / fill.entry;
    double sold = side == LONG ? fill.exit : fill.entry;
    StockDay made;
    made.symbol = prices.symbols[row];
    made.day = prices.days[day];
    made.trades = 1;
    made.grossPnl = side * shares * (fill.exit - fill.entry);
    made.costs = shares * (fill.entry * fill.slippageIn + fill.exit * fill.slippageOut) / PERCENT
                 + costs.regulatoryFees.onSale(shares, sold);
    made.netPnl = made.grossPnl - made.costs;
    made.wins = made.netPnl > 0 ? 1 : 0;
    return made;
}
