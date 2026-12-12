#include <gtest/gtest.h>
#include "four_am/FourAmBacktest.hpp"
#include "four_am/FourAmSettings.hpp"
#include "pairs/PriceMatrix.hpp"

namespace
{
    const double CAPITAL = 100000;
    const std::string EVENING = "2026-12-07";
    const std::string TODAY = "2026-12-08";

    FourAmSettings noCosts()
    {
        FourAmSettings settings;
        settings.market.daySlippagePercent = 0;
        settings.preMarketSlippagePercent = 0;
        settings.market.minBars = 2;
        return settings;
    }

    TradingCosts noFees()
    {
        return TradingCosts(json{{"regulatory_fees", {{"sec_fee_per_million", 0}, {"finra_taf_per_share", 0},
                                                      {"finra_taf_max", 0}}}});
    }

    PriceMatrix oneStock(double todayOpen)
    {
        PriceMatrix prices;
        prices.days = {EVENING, TODAY};
        prices.add("A", {{EVENING, 100, 100, 100, 100, 1e6}, {TODAY, todayOpen, todayOpen, todayOpen, todayOpen, 1e6}});
        return prices;
    }

    IntradayBar bar(const std::string& time, double close)
    {
        return {time, close, close, close, close, 100};
    }

    FourAmSettings::Variant variant(bool fade, const std::string& exit, double threshold = 0.5)
    {
        json config = {{"variants", json::array({{{"name", "v"}, {"fade", fade}, {"threshold_percent", threshold},
                                                  {"exit", exit}}})}};
        return FourAmSettings::fromConfig(config, TODAY).variants.front();
    }

    // The night ends at 100; the pre-market jumps to 101 by 04:05, is 100.2 by 04:30 and 99.5 by 05:00
    const OvernightBacktest::BarsBySymbol NIGHT = {{"A", {bar(EVENING + " 20:00:00", 99), bar(TODAY + " 03:59:00", 100)}}};
    const OvernightBacktest::BarsBySymbol PRE_MARKET = {{"A", {bar(TODAY + " 04:00:00", 100.5),
                                                               bar(TODAY + " 04:04:00", 101),
                                                               bar(TODAY + " 04:29:00", 100.2),
                                                               bar(TODAY + " 04:59:00", 99.5)}}};
}

TEST(FourAmSettingsTests, ReadsThePreMarketAndExits)
{
    json config = {{"pre_market", {{"start", "04:00"}, {"jump_minutes", 10}, {"slippage_percent", 0.2}}},
                   {"variants", json::array({{{"name", "a"}, {"exit", "open"}}, {{"name", "b"}, {"exit", "05:00"},
                                                                                 {"fade", false}}})}};
    FourAmSettings settings = FourAmSettings::fromConfig(config, TODAY);
    EXPECT_EQ(settings.jumpMinute, 4 * 60 + 10);
    EXPECT_DOUBLE_EQ(settings.preMarketSlippagePercent, 0.2);
    ASSERT_EQ(settings.variants.size(), 2u);
    EXPECT_TRUE(settings.variants[0].exitAtTheOpen);
    EXPECT_FALSE(settings.variants[1].exitAtTheOpen);
    EXPECT_EQ(settings.variants[1].exitMinute, 5 * 60);
    EXPECT_FALSE(settings.variants[1].fade);
    EXPECT_EQ(settings.forReport().variants.size(), 2u);
}

TEST(FourAmBacktestTests, TheJumpIsTheNightsLastPriceToFiveMinutesIn)
{
    FourAmSettings settings = noCosts();
    PriceMatrix prices = oneStock(100);
    TradingCosts costs = noFees();
    FourAmBacktest backtest(settings, prices, costs);
    EXPECT_NEAR(backtest.jump("A", NIGHT, PRE_MARKET), 0.01, 1e-12);
    EXPECT_EQ(backtest.jump("A", {}, PRE_MARKET), 0);            // no night price
}

TEST(FourAmBacktestTests, ARiseIsSoldShortWhenFadedAndBoughtWhenFollowed)
{
    FourAmSettings settings = noCosts();
    PriceMatrix prices = oneStock(102);
    TradingCosts costs = noFees();
    FourAmBacktest backtest(settings, prices, costs);
    std::vector<int> sides;
    MorningBacktest::Line fadeTo0430, fadeTo0500, followToOpen, tooSmall;
    EXPECT_NEAR(backtest.day(variant(true, "04:30"), {0}, NIGHT, PRE_MARKET, 1, CAPITAL, false, sides, fadeTo0430),
                -CAPITAL * (100.2 / 101 - 1), 1e-6);              // short at 101, covered at 100.2
    EXPECT_EQ(sides, std::vector<int>{-1});
    EXPECT_NEAR(backtest.day(variant(true, "05:00"), {0}, NIGHT, PRE_MARKET, 1, CAPITAL, false, sides, fadeTo0500),
                -CAPITAL * (99.5 / 101 - 1), 1e-6);
    EXPECT_NEAR(backtest.day(variant(false, "open"), {0}, NIGHT, PRE_MARKET, 1, CAPITAL, false, sides, followToOpen),
                CAPITAL * (102.0 / 101 - 1), 1e-6);               // long at 101, sold at the 102 open
    EXPECT_EQ(backtest.day(variant(true, "04:30", 2.0), {0}, NIGHT, PRE_MARKET, 1, CAPITAL, false, sides, tooSmall), 0);
    EXPECT_TRUE(tooSmall.stockDays.empty());                      // a 1% jump is under 2%
}

TEST(FourAmBacktestTests, TheControlMakesAsManyTrades)
{
    FourAmSettings settings = noCosts();
    PriceMatrix prices = oneStock(102);
    TradingCosts costs = noFees();
    FourAmBacktest backtest(settings, prices, costs);
    std::vector<int> sides;
    MorningBacktest::Line rule, control;
    backtest.day(variant(true, "05:00"), {0}, NIGHT, PRE_MARKET, 1, CAPITAL, false, sides, rule);
    backtest.day(variant(true, "05:00"), {0}, NIGHT, PRE_MARKET, 1, CAPITAL, true, sides, control);
    EXPECT_EQ(control.stockDays.size(), rule.stockDays.size());
}
