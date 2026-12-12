#include <gtest/gtest.h>
#include <cmath>
#include "overnight/OvernightBacktest.hpp"
#include "overnight/OvernightSettings.hpp"
#include "pairs/PriceMatrix.hpp"
#include "util/MarketTime.hpp"

namespace
{
    const double CAPITAL = 100000;
    const std::string DAY = "2026-12-08";          // a Tuesday, in winter: New York is UTC-5
    const std::string EVENING = "2026-12-07";

    OvernightSettings noCosts()
    {
        OvernightSettings settings;
        settings.nightSlippagePercent = 0;
        settings.daySlippagePercent = 0;
        settings.minBars = 2;
        return settings;
    }

    TradingCosts noFees()
    {
        return TradingCosts(json{{"regulatory_fees", {{"sec_fee_per_million", 0}, {"finra_taf_per_share", 0},
                                                      {"finra_taf_max", 0}}}});
    }

    // One stock, "A", on two days: the evening before DAY and DAY itself
    PriceMatrix oneStock(double closeBefore, double open, double close)
    {
        PriceMatrix prices;
        prices.days = {EVENING, DAY};
        prices.add("A", {{EVENING, closeBefore, closeBefore, closeBefore, closeBefore, 1e6},
                         {DAY, open, std::max(open, close), std::min(open, close), close, 1e6}});
        return prices;
    }

    IntradayBar bar(const std::string& time, double open, double close)
    {
        return {time, open, std::max(open, close), std::min(open, close), close, 100};
    }

    OvernightSettings::Variant kind(OvernightSettings::Kind kind)
    {
        OvernightSettings::Variant variant;
        variant.name = "test";
        variant.kind = kind;
        return variant;
    }
}

TEST(OvernightSettingsTests, ReadsTheNightAndEachKind)
{
    json config = {{"night", {{"feed", "sip"}, {"start", "21:00"}, {"end", "04:00"}, {"min_bars", 5}}},
                   {"variants", json::array({{{"name", "n"}, {"kind", "night_held"}},
                                             {{"name", "r"}, {"kind", "rsi"}, {"period", 45}, {"oversold", 25}},
                                             {{"name", "m"}, {"kind", "meanrev"}, {"moving_average_period", 60},
                                              {"stop_loss_percent", 1}}})}};
    OvernightSettings settings = OvernightSettings::fromConfig(config, "2026-12-07");
    EXPECT_EQ(settings.feed, "sip");
    EXPECT_EQ(settings.nightStartMinute, 21 * 60);
    EXPECT_EQ(settings.nightMinutes(), 7 * 60);
    EXPECT_EQ(settings.end, "2026-12-07");
    ASSERT_EQ(settings.variants.size(), 3u);
    EXPECT_FALSE(settings.variants[0].isRule());
    EXPECT_EQ(settings.variants[1].kind, OvernightSettings::Kind::Rsi);
    EXPECT_EQ(settings.variants[1].period, 45);
    EXPECT_EQ(settings.variants[2].kind, OvernightSettings::Kind::MeanReversion);
    EXPECT_DOUBLE_EQ(settings.variants[2].stopLossPercent, 1);
}

TEST(OvernightBacktestTests, TheNightIsTheEveningBeforeToTheMorning)
{
    OvernightSettings settings = noCosts();
    PriceMatrix prices = oneStock(100, 100, 100);
    TradingCosts costs = noFees();
    OvernightBacktest backtest(settings, prices, costs);
    std::time_t from = 0, to = 0;
    backtest.nightTimes(DAY, from, to);
    EXPECT_EQ(MarketTime::formatUtc(from), "2026-12-08T01:00:00Z");   // 20:00 New York on the 7th
    EXPECT_EQ(MarketTime::formatUtc(to), "2026-12-08T09:00:00Z");     // 04:00 New York on the 8th
    EXPECT_EQ(backtest.minutesIntoNight(EVENING + " 20:30:00", DAY), 30);
    EXPECT_EQ(backtest.minutesIntoNight(DAY + " 01:00:00", DAY), 5 * 60);
}

TEST(OvernightBacktestTests, HoldingTheNightBuysTheFirstBarAndSellsTheLast)
{
    OvernightSettings settings = noCosts();
    PriceMatrix prices = oneStock(100, 105, 99);
    TradingCosts costs = noFees();
    OvernightBacktest backtest(settings, prices, costs);
    OvernightBacktest::BarsBySymbol night = {{"A", {bar(EVENING + " 20:00:00", 100, 101),
                                                    bar(DAY + " 03:59:00", 102, 104)}}};
    std::vector<OvernightBacktest::Entry> entries;
    MorningBacktest::Line line;
    double pnl = backtest.day(kind(OvernightSettings::Kind::NightHeld), {0}, night, 1, CAPITAL, false, entries, line);
    EXPECT_NEAR(pnl, CAPITAL * 0.04, 1e-6);            // 100 to 104
    ASSERT_EQ(line.stockDays.size(), 1u);
    EXPECT_EQ(line.stockDays[0].trades, 1);

    MorningBacktest::Line closeToOpen, day;
    EXPECT_NEAR(backtest.day(kind(OvernightSettings::Kind::CloseToOpen), {0}, night, 1, CAPITAL, false, entries,
                             closeToOpen), CAPITAL * 0.05, 1e-6);      // 100 to 105
    EXPECT_NEAR(backtest.day(kind(OvernightSettings::Kind::OpenToClose), {0}, night, 1, CAPITAL, false, entries,
                             day), CAPITAL * (99.0 / 105 - 1), 1e-6);
}

TEST(OvernightBacktestTests, AThinNightIsntTraded)
{
    OvernightSettings settings = noCosts();
    settings.minBars = 3;
    PriceMatrix prices = oneStock(100, 100, 100);
    TradingCosts costs = noFees();
    OvernightBacktest backtest(settings, prices, costs);
    OvernightBacktest::BarsBySymbol night = {{"A", {bar(EVENING + " 20:00:00", 100, 101),
                                                    bar(DAY + " 03:59:00", 102, 104)}}};
    std::vector<OvernightBacktest::Entry> entries;
    MorningBacktest::Line line;
    EXPECT_EQ(backtest.day(kind(OvernightSettings::Kind::NightHeld), {0}, night, 1, CAPITAL, false, entries, line), 0);
    EXPECT_TRUE(line.stockDays.empty());
}

TEST(OvernightBacktestTests, CostsComeOffBothFills)
{
    OvernightSettings settings = noCosts();
    settings.nightSlippagePercent = 0.10;
    PriceMatrix prices = oneStock(100, 100, 100);
    TradingCosts costs = noFees();
    OvernightBacktest backtest(settings, prices, costs);
    OvernightBacktest::BarsBySymbol night = {{"A", {bar(EVENING + " 20:00:00", 100, 100),
                                                    bar(DAY + " 03:59:00", 100, 100)}}};
    std::vector<OvernightBacktest::Entry> entries;
    MorningBacktest::Line line;
    double pnl = backtest.day(kind(OvernightSettings::Kind::NightHeld), {0}, night, 1, CAPITAL, false, entries, line);
    EXPECT_NEAR(pnl, -CAPITAL * 0.002, 1e-6);           // 0.10% in, 0.10% out
}

TEST(OvernightBacktestTests, TheLiveFormulas)
{
    // RSI over 3 closes: one gain of 2, one loss of 1 -> 100 - 100 / (1 + 2) = 66.67
    std::vector<double> closes = {10, 12, 11};
    EXPECT_NEAR(OvernightBacktest::rsi(closes, 3, 3), 100 - 100 / 3.0, 1e-9);
    EXPECT_DOUBLE_EQ(OvernightBacktest::rsi({10, 11, 12}, 3, 3), 100);   // only gains
    EXPECT_DOUBLE_EQ(OvernightBacktest::rsi({10, 10, 10}, 3, 3), 50);    // nothing to go on
    // z of the last close against the mean of all four, over their (population) sd
    std::vector<double> prices = {1, 2, 3, 4};
    double sd = std::sqrt(((1.5 * 1.5) * 2 + (0.5 * 0.5) * 2) / 4);
    EXPECT_NEAR(OvernightBacktest::zScore(prices, 4, 4, 4), (4 - 2.5) / sd, 1e-9);
}

TEST(OvernightBacktestTests, RsiBuysTheDipAtTheNextOpenAndSellsTheRecovery)
{
    OvernightSettings settings = noCosts();
    PriceMatrix prices = oneStock(100, 100, 100);
    TradingCosts costs = noFees();
    OvernightBacktest backtest(settings, prices, costs);
    OvernightSettings::Variant rsi = kind(OvernightSettings::Kind::Rsi);
    rsi.period = 3;
    rsi.oversold = 30;
    rsi.overbought = 70;
    // Falls (RSI 0: buy at the next open, 95), then rises (RSI 100: sell at the next open, 99)
    OvernightBacktest::BarsBySymbol night = {{"A", {bar(EVENING + " 20:00:00", 100, 100),
                                                    bar(EVENING + " 20:01:00", 100, 98),
                                                    bar(EVENING + " 20:02:00", 98, 96),
                                                    bar(EVENING + " 20:03:00", 95, 97),
                                                    bar(EVENING + " 20:04:00", 97, 98),
                                                    bar(EVENING + " 20:05:00", 99, 99),
                                                    bar(EVENING + " 20:06:00", 99, 99)}}};
    std::vector<OvernightBacktest::Entry> entries;
    MorningBacktest::Line line;
    double pnl = backtest.day(rsi, {0}, night, 1, CAPITAL, false, entries, line);
    ASSERT_EQ(line.stockDays.size(), 1u);
    EXPECT_NEAR(pnl, CAPITAL * (99.0 / 95 - 1), 1e-6);
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].minute, 3);
    EXPECT_EQ(entries[0].holdMinutes, 2);

    // The control copies it: one trade, on the night's bars
    MorningBacktest::Line control;
    backtest.day(rsi, {0}, night, 1, CAPITAL, true, entries, control);
    EXPECT_EQ(control.stockDays.size(), 1u);
}

TEST(OvernightBacktestTests, ARuleStillHoldingSellsAtTheNightsLastBar)
{
    OvernightSettings settings = noCosts();
    PriceMatrix prices = oneStock(100, 100, 100);
    TradingCosts costs = noFees();
    OvernightBacktest backtest(settings, prices, costs);
    OvernightSettings::Variant rsi = kind(OvernightSettings::Kind::Rsi);
    rsi.period = 3;
    OvernightBacktest::BarsBySymbol night = {{"A", {bar(EVENING + " 20:00:00", 100, 100),
                                                    bar(EVENING + " 20:01:00", 100, 98),
                                                    bar(EVENING + " 20:02:00", 98, 96),
                                                    bar(DAY + " 03:59:00", 95, 94)}}};
    std::vector<OvernightBacktest::Entry> entries;
    MorningBacktest::Line line;
    double pnl = backtest.day(rsi, {0}, night, 1, CAPITAL, false, entries, line);
    EXPECT_NEAR(pnl, CAPITAL * (94.0 / 95 - 1), 1e-6);
}

TEST(OvernightBacktestTests, TheUniverseIsTheMostTradedThenTheFunds)
{
    OvernightSettings settings = noCosts();
    settings.stocks = 1;
    settings.formationDays = 1;
    settings.funds = {"SPY"};
    PriceMatrix prices;
    prices.days = {EVENING, DAY};
    for (const auto& [symbol, volume] : std::vector<std::pair<std::string, double>>{{"SPY", 9e9}, {"BIG", 5e9},
                                                                                       {"SMALL", 1e6}})
        prices.add(symbol, {{EVENING, 50, 50, 50, 50, volume}, {DAY, 50, 50, 50, 50, volume}});
    TradingCosts costs = noFees();
    OvernightBacktest backtest(settings, prices, costs);
    std::vector<size_t> rows = backtest.universe(1);
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(prices.symbols[rows[0]], "BIG");
    EXPECT_EQ(prices.symbols[rows[1]], "SPY");
}
