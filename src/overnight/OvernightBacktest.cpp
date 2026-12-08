#include "OvernightBacktest.hpp"

#include <algorithm>
#include <cmath>
#include <set>
#include "../util/MarketTime.hpp"

namespace
{
    const double PERCENT = 100.0;
    const double RSI_NEUTRAL = 50.0;      // no gains or losses to go on (as the live RSI)
    const double RSI_MAXIMUM = 100.0;     // only gains
    const int LONG = 1, SHORT = -1;
    const int FEWEST_BARS = 2;            // one to buy at and a later one to sell at
}

OvernightBacktest::OvernightBacktest(const OvernightSettings& settings, const PriceMatrix& prices,
                                     const TradingCosts& costs)
    : settings(settings), prices(prices), costs(costs), random(settings.randomSeed)
{
}

std::vector<size_t>
OvernightBacktest::universe(size_t day) const
{
    std::set<size_t> excluded;
    for (const auto& symbol : settings.funds)
        excluded.insert(prices.row(symbol));
    for (const auto& symbol : settings.notStocks)
        excluded.insert(prices.row(symbol));

    std::vector<size_t> rows;
    const double anyDollarVolume = 0;
    for (size_t row : prices.liquid(day, settings.formationDays, settings.minPrice, anyDollarVolume,
                                    settings.stocks + excluded.size()))
        if (!excluded.count(row) && rows.size() < settings.stocks)
            rows.push_back(row);
    for (const auto& symbol : settings.funds)
        if (prices.row(symbol) < prices.stocks())
            rows.push_back(prices.row(symbol));
    return rows;
}

void
OvernightBacktest::nightTimes(const std::string& date, std::time_t& from, std::time_t& to) const
{
    from = MarketTime::atNewYorkMinute(date, settings.nightStartMinute - MarketTime::MINUTES_PER_DAY);
    to = MarketTime::atNewYorkMinute(date, settings.nightEndMinute);
}

int
OvernightBacktest::minutesIntoNight(const std::string& barTime, const std::string& date) const
{
    int minute = MarketTime::minuteOfDay(barTime);
    if (MarketTime::datePart(barTime) == date)
        return minute + MarketTime::MINUTES_PER_DAY - settings.nightStartMinute;   // after midnight
    return minute - settings.nightStartMinute;                                     // the evening before
}

double
OvernightBacktest::day(const OvernightSettings::Variant& variant, const std::vector<size_t>& rows,
                       const BarsBySymbol& night, size_t day, double equity, bool control,
                       std::vector<Entry>& entries, MorningBacktest::Line& line)
{
    if (rows.empty() || equity <= 0)
        return 0;
    double slice = equity / static_cast<double>(rows.size());
    if (!variant.isRule())
        return heldSession(variant, rows, night, day, slice, control, line);

    const std::string& date = prices.days[day];
    if (control)
        return randomCopies(rows, night, date, slice, entries, line);
    entries.clear();
    double pnl = 0;
    for (size_t row : rows)
        if (const auto* bars = tradable(night, prices.symbols[row]))
            pnl += ruleNight(variant, prices.symbols[row], *bars, date, slice, entries, line);
    return pnl;
}

double
OvernightBacktest::heldSession(const OvernightSettings::Variant& variant, const std::vector<size_t>& rows,
                               const BarsBySymbol& night, size_t day, double slice, bool control,
                               MorningBacktest::Line& line)
{
    std::bernoulli_distribution coin;
    const std::string& date = prices.days[day];
    double pnl = 0;
    for (size_t row : rows)
    {
        const std::string& symbol = prices.symbols[row];
        double entry = 0, exit = 0, slippage = settings.daySlippagePercent;
        if (variant.kind == OvernightSettings::Kind::NightHeld)
        {
            if (const auto* bars = tradable(night, symbol))
            {
                entry = bars->front().open;
                exit = bars->back().close;
                slippage = settings.nightSlippagePercent;
            }
        }
        else if (variant.kind == OvernightSettings::Kind::CloseToOpen && day > 0)
        {
            entry = prices.close[row][day - 1];
            exit = prices.open[row][day];
        }
        else if (variant.kind == OvernightSettings::Kind::OpenToClose)
        {
            entry = prices.open[row][day];
            exit = prices.close[row][day];
        }
        if (entry <= 0 || exit <= 0)
            continue;
        int side = control && coin(random) ? SHORT : LONG;
        StockDay made = trade(symbol, date, side, slice, entry, exit, slippage);
        pnl += made.netPnl;
        line.stockDays.push_back(made);
    }
    return pnl;
}

double
OvernightBacktest::ruleNight(const OvernightSettings::Variant& variant, const std::string& symbol,
                             const std::vector<IntradayBar>& bars, const std::string& date, double slice,
                             std::vector<Entry>& entries, MorningBacktest::Line& line) const
{
    std::vector<double> closes;
    closes.reserve(bars.size());
    double pnl = 0;
    bool holding = false;
    size_t entryBar = 0;

    auto sell = [&](size_t exitBar, double exitPrice) {
        StockDay made = trade(symbol, date, LONG, slice, bars[entryBar].open, exitPrice, settings.nightSlippagePercent);
        pnl += made.netPnl;
        line.stockDays.push_back(made);
        int minute = minutesIntoNight(bars[entryBar].time, date);
        entries.push_back({minute, std::max(0, minutesIntoNight(bars[exitBar].time, date) - minute)});
        holding = false;
    };

    // Each bar's close decides; the order fills at the next bar's open
    for (size_t i = 0; i + 1 < bars.size(); i++)
    {
        closes.push_back(bars[i].close);
        if (holding && exits(variant, closes, closes.size(), bars[entryBar].open))
            sell(i + 1, bars[i + 1].open);
        else if (!holding && enters(variant, closes, closes.size()))
        {
            holding = true;
            entryBar = i + 1;
        }
    }
    if (holding)
        sell(bars.size() - 1, bars.back().close);   // out at the night's last bar
    return pnl;
}

double
OvernightBacktest::randomCopies(const std::vector<size_t>& rows, const BarsBySymbol& night, const std::string& date,
                                double slice, const std::vector<Entry>& entries, MorningBacktest::Line& line)
{
    std::vector<std::pair<std::string, const std::vector<IntradayBar>*>> traded;
    for (size_t row : rows)
        if (const auto* bars = tradable(night, prices.symbols[row]))
            traded.push_back({prices.symbols[row], bars});
    if (traded.empty())
        return 0;

    double pnl = 0;
    std::uniform_int_distribution<size_t> pickStock(0, traded.size() - 1);
    for (const auto& copied : entries)
    {
        // In at a random bar's open (not the last: something has to be left to sell into), out at the first bar
        // as long after, or at the night's last bar
        const auto& [symbol, bars] = traded[pickStock(random)];
        std::uniform_int_distribution<size_t> pickBar(0, bars->size() - 2);
        auto in = bars->begin() + static_cast<std::ptrdiff_t>(pickBar(random));
        int sellAt = minutesIntoNight(in->time, date) + copied.holdMinutes;
        auto out = std::find_if(in + 1, bars->end(),
                                [&](const IntradayBar& bar) { return minutesIntoNight(bar.time, date) >= sellAt; });
        double exit = out == bars->end() ? bars->back().close : out->open;
        StockDay made = trade(symbol, date, LONG, slice, in->open, exit, settings.nightSlippagePercent);
        pnl += made.netPnl;
        line.stockDays.push_back(made);
    }
    return pnl;
}

bool
OvernightBacktest::enters(const OvernightSettings::Variant& variant, const std::vector<double>& closes, size_t end) const
{
    if (variant.kind == OvernightSettings::Kind::Rsi)
        return end >= static_cast<size_t>(variant.period) && rsi(closes, end, variant.period) < variant.oversold;
    size_t needed = static_cast<size_t>(std::max(variant.averagePeriod, variant.lookbackPeriod));
    return end >= needed && zScore(closes, end, variant.averagePeriod, variant.lookbackPeriod) <= -variant.entryZ;
}

bool
OvernightBacktest::exits(const OvernightSettings::Variant& variant, const std::vector<double>& closes, size_t end,
                         double entry) const
{
    double change = (closes[end - 1] / entry - 1) * PERCENT;
    if (variant.stopLossPercent > 0 && change <= -variant.stopLossPercent)
        return true;
    if (variant.takeProfitPercent > 0 && change >= variant.takeProfitPercent)
        return true;
    if (variant.kind == OvernightSettings::Kind::Rsi)
        return end >= static_cast<size_t>(variant.period) && rsi(closes, end, variant.period) > variant.overbought;
    size_t needed = static_cast<size_t>(std::max(variant.averagePeriod, variant.lookbackPeriod));
    return end >= needed && zScore(closes, end, variant.averagePeriod, variant.lookbackPeriod) >= -variant.exitZ;
}

const std::vector<IntradayBar>*
OvernightBacktest::tradable(const BarsBySymbol& night, const std::string& symbol) const
{
    auto found = night.find(symbol);
    if (found == night.end() || found->second.size() < static_cast<size_t>(std::max(settings.minBars, FEWEST_BARS)))
        return nullptr;
    return &found->second;
}

StockDay
OvernightBacktest::trade(const std::string& symbol, const std::string& date, int side, double slice, double entry,
                         double exit, double slippagePercent) const
{
    double shares = slice / entry;
    double slippage = slippagePercent / PERCENT;
    double sold = side == LONG ? exit : entry;
    StockDay made;
    made.symbol = symbol;
    made.day = date;
    made.trades = 1;
    made.grossPnl = side * shares * (exit - entry);
    made.costs = shares * (entry + exit) * slippage + costs.regulatoryFees.onSale(shares, sold);
    made.netPnl = made.grossPnl - made.costs;
    made.wins = made.netPnl > 0 ? 1 : 0;
    return made;
}

double
OvernightBacktest::rsi(const std::vector<double>& closes, size_t end, int period)
{
    size_t count = std::min(end, static_cast<size_t>(period));
    if (count <= 1)
        return RSI_NEUTRAL;
    double gains = 0, losses = 0;
    for (size_t i = end - count + 1; i < end; i++)
    {
        double change = closes[i] - closes[i - 1];
        if (change > 0)
            gains += change;
        else
            losses -= change;
    }
    if (gains == 0 && losses == 0)
        return RSI_NEUTRAL;
    if (losses == 0)
        return RSI_MAXIMUM;
    double steps = static_cast<double>(count - 1);
    return RSI_MAXIMUM - RSI_MAXIMUM / (1 + (gains / steps) / (losses / steps));
}

double
OvernightBacktest::zScore(const std::vector<double>& closes, size_t end, int averagePeriod, int lookbackPeriod)
{
    double mean = 0;
    for (size_t i = end - averagePeriod; i < end; i++)
        mean += closes[i];
    mean /= averagePeriod;

    double lookbackMean = 0;
    for (size_t i = end - lookbackPeriod; i < end; i++)
        lookbackMean += closes[i];
    lookbackMean /= lookbackPeriod;
    double variance = 0;
    for (size_t i = end - lookbackPeriod; i < end; i++)
        variance += (closes[i] - lookbackMean) * (closes[i] - lookbackMean);
    double sd = std::sqrt(variance / lookbackPeriod);
    return sd > 0 ? (closes[end - 1] - mean) / sd : 0.0;
}
