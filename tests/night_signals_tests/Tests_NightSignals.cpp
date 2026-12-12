#include <gtest/gtest.h>
#include "night_signals/NightSignalsBacktest.hpp"
#include "night_signals/NightSignalsSettings.hpp"
#include "pairs/PriceMatrix.hpp"

namespace
{
    const double CAPITAL = 100000;
    const std::string YESTERDAY = "2026-12-07";
    const std::string TODAY = "2026-12-08";

    NightSignalsSettings noCosts()
    {
        NightSignalsSettings settings;
        settings.market.daySlippagePercent = 0;
        settings.market.nightSlippagePercent = 0;
        settings.market.minBars = 2;
        return settings;
    }

    TradingCosts noFees()
    {
        return TradingCosts(json{{"regulatory_fees", {{"sec_fee_per_million", 0}, {"finra_taf_per_share", 0},
                                                      {"finra_taf_max", 0}}}});
    }

    // "A": yesterday open..close, today open..close
    PriceMatrix oneStock(double yesterdayOpen, double yesterdayClose, double todayOpen, double todayClose)
    {
        PriceMatrix prices;
        prices.days = {YESTERDAY, TODAY};
        prices.add("A", {{YESTERDAY, yesterdayOpen, yesterdayOpen, yesterdayClose, yesterdayClose, 1e6},
                         {TODAY, todayOpen, todayOpen, todayClose, todayClose, 1e6}});
        return prices;
    }

    IntradayBar bar(const std::string& time, double close)
    {
        return {time, close, close, close, close, 100};
    }

    NightSignalsSettings::Variant variant(NightSignalsSettings::Signal signal, NightSignalsSettings::Exit exit,
                                          bool follow = true, double threshold = 1.0)
    {
        NightSignalsSettings::Variant made;
        made.name = "test";
        made.signal = signal;
        made.exit = exit;
        made.follow = follow;
        made.thresholdPercent = threshold;
        return made;
    }

    const NightSignalsBacktest::BarsBySymbol NO_BARS;
}

TEST(NightSignalsSettingsTests, ReadsTheMarketAndTheVariants)
{
    json config = {{"start", "2025-01-02"}, {"night", {{"min_bars", 5}}}, {"night_slippage_percent", 0.18},
                   {"day", {{"first_hour_end", "10:00"}}},
                   {"variants", json::array({{{"name", "a"}, {"signal", "night_move"}, {"follow", false},
                                              {"exit", "day_close"}, {"threshold_percent", 2}},
                                             {{"name", "b"}, {"signal", "close_sell_off"}, {"exit", "night_end"}}})}};
    NightSignalsSettings settings = NightSignalsSettings::fromConfig(config, "2026-12-11");
    EXPECT_EQ(settings.market.minBars, 5);
    EXPECT_DOUBLE_EQ(settings.market.nightSlippagePercent, 0.18);
    EXPECT_TRUE(settings.market.variants.empty());
    EXPECT_EQ(settings.firstHourEndMinute, 10 * 60);
    ASSERT_EQ(settings.variants.size(), 2u);
    EXPECT_FALSE(settings.variants[0].follow);
    EXPECT_EQ(settings.variants[0].exit, NightSignalsSettings::Exit::DayClose);
    EXPECT_TRUE(settings.variants[0].entersAtTheOpen());
    EXPECT_EQ(settings.variants[1].signal, NightSignalsSettings::Signal::CloseSellOff);
    EXPECT_FALSE(settings.variants[1].entersAtTheOpen());
    EXPECT_EQ(settings.forReport().variants.size(), 2u);
}

TEST(NightSignalsBacktestTests, ThePriceAtATimeIsTheCloseOfTheBarBeforeIt)
{
    std::vector<IntradayBar> bars = {bar(TODAY + " 09:30:00", 100), bar(TODAY + " 10:29:00", 103),
                                     bar(TODAY + " 10:30:00", 104)};
    EXPECT_DOUBLE_EQ(NightSignalsBacktest::priceBefore(bars, 10 * 60 + 30, 9 * 60 + 30), 103);
    EXPECT_DOUBLE_EQ(NightSignalsBacktest::priceBefore(bars, 9 * 60 + 30, 9 * 60 + 30), 0);   // nothing before
}

TEST(NightSignalsBacktestTests, ABigNightMoveIsFollowedOrFaded)
{
    NightSignalsSettings settings = noCosts();
    PriceMatrix prices = oneStock(100, 100, 102, 104);
    TradingCosts costs = noFees();
    NightSignalsBacktest backtest(settings, prices, costs);
    NightSignalsBacktest::BarsBySymbol night = {{"A", {bar(YESTERDAY + " 20:00:00", 101),
                                                       bar(TODAY + " 03:59:00", 102)}}};   // +2% on the close
    NightSignalsBacktest::Market session{night, NO_BARS, NO_BARS};
    using S = NightSignalsSettings::Signal;
    using E = NightSignalsSettings::Exit;
    EXPECT_EQ(backtest.signal(variant(S::NightMove, E::DayClose, true), 0, session, 1), 1);
    EXPECT_EQ(backtest.signal(variant(S::NightMove, E::DayClose, false), 0, session, 1), -1);
    EXPECT_EQ(backtest.signal(variant(S::NightMove, E::DayClose, true, 3.0), 0, session, 1), 0);   // under 3%

    std::vector<int> sides;
    MorningBacktest::Line follow, fade;
    double gained = backtest.day(variant(S::NightMove, E::DayClose, true), {0}, session, 1, CAPITAL, false, sides,
                                 follow);
    EXPECT_NEAR(gained, CAPITAL * (104.0 / 102 - 1), 1e-6);     // long from the 09:30 open to the close
    EXPECT_EQ(sides, std::vector<int>{1});
    double faded = backtest.day(variant(S::NightMove, E::DayClose, false), {0}, session, 1, CAPITAL, false, sides,
                                fade);
    EXPECT_NEAR(faded, -gained, 1e-6);
}

TEST(NightSignalsBacktestTests, AFirstHourTradeSellsAt1030)
{
    NightSignalsSettings settings = noCosts();
    PriceMatrix prices = oneStock(100, 100, 102, 90);
    TradingCosts costs = noFees();
    NightSignalsBacktest backtest(settings, prices, costs);
    NightSignalsBacktest::BarsBySymbol night = {{"A", {bar(YESTERDAY + " 20:00:00", 101),
                                                       bar(TODAY + " 03:59:00", 102)}}};
    NightSignalsBacktest::BarsBySymbol today = {{"A", {bar(TODAY + " 09:30:00", 102), bar(TODAY + " 10:29:00", 105)}}};
    NightSignalsBacktest::Market session{night, today, NO_BARS};
    std::vector<int> sides;
    MorningBacktest::Line line;
    double pnl = backtest.day(variant(NightSignalsSettings::Signal::NightMove, NightSignalsSettings::Exit::FirstHour),
                              {0}, session, 1, CAPITAL, false, sides, line);
    EXPECT_NEAR(pnl, CAPITAL * (105.0 / 102 - 1), 1e-6);
}

TEST(NightSignalsBacktestTests, ALastHourFallIsBoughtAtTheCloseAndSoldAtTheOpenOrTheNightsEnd)
{
    NightSignalsSettings settings = noCosts();
    settings.market.nightSlippagePercent = 0.18;
    PriceMatrix prices = oneStock(100, 98, 99, 100);        // closed at 98, opened at 99
    TradingCosts costs = noFees();
    NightSignalsBacktest backtest(settings, prices, costs);
    NightSignalsBacktest::BarsBySymbol yesterday = {{"A", {bar(YESTERDAY + " 14:59:00", 100),
                                                           bar(YESTERDAY + " 15:59:00", 98)}}};   // -2% last hour
    NightSignalsBacktest::BarsBySymbol night = {{"A", {bar(YESTERDAY + " 20:00:00", 98.5),
                                                       bar(TODAY + " 03:59:00", 99.5)}}};
    NightSignalsBacktest::Market session{night, NO_BARS, yesterday};
    using S = NightSignalsSettings::Signal;
    using E = NightSignalsSettings::Exit;
    std::vector<int> sides;
    MorningBacktest::Line atTheOpen, atTheNightsEnd;
    EXPECT_NEAR(backtest.day(variant(S::CloseSellOff, E::NextOpen), {0}, session, 1, CAPITAL, false, sides, atTheOpen),
                CAPITAL * (99.0 / 98 - 1), 1e-6);
    double shares = CAPITAL / 98;
    EXPECT_NEAR(backtest.day(variant(S::CloseSellOff, E::NightEnd), {0}, session, 1, CAPITAL, false, sides,
                             atTheNightsEnd),
                shares * (99.5 - 98) - shares * 99.5 * 0.0018, 1e-6);   // the night's spread on the way out

    EXPECT_EQ(backtest.signal(variant(S::DayLoser, E::NextOpen, true, 2.0), 0, session, 1), 1);   // 100 -> 98
    EXPECT_EQ(backtest.signal(variant(S::DayLoser, E::NextOpen, true, 3.0), 0, session, 1), 0);
}

TEST(NightSignalsBacktestTests, TheControlCopiesTheRulesTradesOnRandomStocks)
{
    NightSignalsSettings settings = noCosts();
    PriceMatrix prices;
    prices.days = {YESTERDAY, TODAY};
    prices.add("A", {{YESTERDAY, 100, 100, 100, 100, 1e6}, {TODAY, 102, 102, 104, 104, 1e6}});
    prices.add("B", {{YESTERDAY, 50, 50, 50, 50, 1e6}, {TODAY, 50, 50, 49, 49, 1e6}});
    TradingCosts costs = noFees();
    NightSignalsBacktest backtest(settings, prices, costs);
    NightSignalsBacktest::BarsBySymbol night = {{"A", {bar(YESTERDAY + " 20:00:00", 101),
                                                       bar(TODAY + " 03:59:00", 102)}}};
    NightSignalsBacktest::Market session{night, NO_BARS, NO_BARS};
    auto rule = variant(NightSignalsSettings::Signal::NightMove, NightSignalsSettings::Exit::DayClose);
    std::vector<int> sides;
    MorningBacktest::Line chosen, control;
    backtest.day(rule, {0, 1}, session, 1, CAPITAL, false, sides, chosen);
    ASSERT_EQ(chosen.stockDays.size(), 1u);                  // only A moved at night
    backtest.day(rule, {0, 1}, session, 1, CAPITAL, true, sides, control);
    EXPECT_EQ(control.stockDays.size(), 1u);                 // as many trades, on A or B
}
