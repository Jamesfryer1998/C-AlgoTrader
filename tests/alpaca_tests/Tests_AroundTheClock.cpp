#include <gtest/gtest.h>
#include <vector>
#include "alpaca/AlpacaBroker.hpp"
#include "alpaca/OvernightQuoteBars.hpp"
#include "util/MarketTime.hpp"

// ---------- 23/5: orders outside regular hours ----------

TEST(AroundTheClockTests, ExtendedHoursOrdersAreLimitsPastThePrice)
{
    Order buy(OrderType::BUY, "WMT", 3, 100.0f);
    buy.setStopLoss(5);
    buy.setTakeProfit(5);
    json body = AlpacaBroker::buildExtendedHoursJson(buy, 0.2);
    EXPECT_EQ(body["type"], "limit");
    EXPECT_EQ(body["limit_price"], "100.20");          // up for a buy: crosses the spread
    EXPECT_EQ(body["time_in_force"], "day");
    EXPECT_TRUE(body["extended_hours"].get<bool>());
    EXPECT_FALSE(body.contains("order_class"));        // no brackets outside regular hours

    Order sell(OrderType::SELL, "WMT", 3, 100.0f);
    EXPECT_EQ(AlpacaBroker::buildExtendedHoursJson(sell, 0.2)["limit_price"], "99.80");
}

TEST(AroundTheClockTests, OffItNeverSendsExtendedHoursOrders)
{
    AlpacaBroker broker(json{{"alpaca", {{"dry_run", true}}}});
    EXPECT_FALSE(broker.sendsExtendedHoursOrders());
}

// ---------- 23/5: night bars from quotes ----------

namespace
{
    // 2026-12-09 21:30:10 New York (EST, UTC-5) = 2026-12-10 02:30:10 UTC: a Wednesday night
    const std::time_t WEDNESDAY_NIGHT = MarketTime::parseUtc("2026-12-10T02:30:10Z");
    const std::time_t A_MINUTE_LATER = WEDNESDAY_NIGHT + 60;

    json quotes(std::time_t at, double bid, double ask)
    {
        return {{"quotes", {{"WMT", {{"bp", bid}, {"ap", ask}, {"t", MarketTime::formatUtc(at)}}}}}};
    }
}

TEST(AroundTheClockTests, TheNightIsSundayToThursdayEvenings)
{
    EXPECT_TRUE(OvernightQuoteBars::isNight(WEDNESDAY_NIGHT));
    EXPECT_TRUE(OvernightQuoteBars::isNight(MarketTime::parseUtc("2026-12-10T08:59:00Z")));    // 03:59 Thursday
    EXPECT_FALSE(OvernightQuoteBars::isNight(MarketTime::parseUtc("2026-12-10T09:00:00Z")));   // 04:00: pre-market
    EXPECT_FALSE(OvernightQuoteBars::isNight(MarketTime::parseUtc("2026-12-10T15:00:00Z")));   // 10:00: the day
    EXPECT_FALSE(OvernightQuoteBars::isNight(MarketTime::parseUtc("2026-12-12T02:00:00Z")));   // Friday 21:00
    EXPECT_TRUE(OvernightQuoteBars::isNight(MarketTime::parseUtc("2026-12-14T02:00:00Z")));    // Sunday 21:00
}

TEST(AroundTheClockTests, AMinutesQuotesMakeItsBarOnceTheNextMinuteStarts)
{
    OvernightQuoteBars bars(json::object(), {"WMT"});
    std::vector<MarketCondition> made;
    auto keep = [&](const MarketCondition& bar) { made.push_back(bar); };
    bars.addQuotes(quotes(WEDNESDAY_NIGHT, 99, 101), WEDNESDAY_NIGHT, keep);           // mid 100: the open
    bars.addQuotes(quotes(WEDNESDAY_NIGHT + 20, 101, 103), WEDNESDAY_NIGHT + 20, keep); // mid 102: the close so far
    EXPECT_TRUE(made.empty());
    bars.addQuotes(quotes(A_MINUTE_LATER, 103, 105), A_MINUTE_LATER, keep);
    ASSERT_EQ(made.size(), 1u);
    EXPECT_EQ(made[0].Ticker, "WMT");
    EXPECT_EQ(made[0].DateTime, "2026-12-09 21:30:00");
    EXPECT_FLOAT_EQ(made[0].Open, 100);
    EXPECT_FLOAT_EQ(made[0].Close, 102);
}

TEST(AroundTheClockTests, AStaleQuoteMakesNothing)
{
    OvernightQuoteBars bars(json::object(), {"WMT"});
    std::vector<MarketCondition> made;
    auto keep = [&](const MarketCondition& bar) { made.push_back(bar); };
    std::time_t old = WEDNESDAY_NIGHT - 3600;   // an hour old: the stock isn't quoting
    bars.addQuotes(quotes(old, 99, 101), WEDNESDAY_NIGHT, keep);
    bars.addQuotes(quotes(old, 99, 101), A_MINUTE_LATER, keep);
    bars.addQuotes(quotes(old, 99, 101), A_MINUTE_LATER + 60, keep);
    EXPECT_TRUE(made.empty());
}

TEST(AroundTheClockTests, WithoutBracketIsASimpleDayOrder)
{
    Order buy(OrderType::BUY, "WMT", 3, 100.0f);
    buy.setStopLoss(5);
    buy.setTakeProfit(5);
    json bracket = AlpacaBroker::buildOrderJson(buy);
    ASSERT_EQ(bracket["order_class"], "bracket");
    json simple = AlpacaBroker::withoutBracket(bracket);
    EXPECT_FALSE(simple.contains("order_class"));
    EXPECT_FALSE(simple.contains("stop_loss"));
    EXPECT_FALSE(simple.contains("take_profit"));
    EXPECT_EQ(simple["time_in_force"], "day");
    EXPECT_EQ(simple["qty"], bracket["qty"]);
}
