#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include "alpaca/FillLedger.hpp"
#include "util/MarketTime.hpp"

namespace fs = std::filesystem;

namespace
{
    const std::string TRADING_URL = "https://paper-api.example";

    // A fresh records folder, with the ledger already started (so its orders count) an hour before these
    std::string freshFolder(const std::string& name)
    {
        fs::path folder = fs::temp_directory_path() / ("fill_ledger_" + name);
        fs::remove_all(folder);
        fs::create_directories(folder);
        std::ofstream(folder / FillLedger::SINCE_FILE) << "2026-12-18T00:00:00Z\n";
        std::ofstream(folder / FillLedger::FILLS_FILE) << "time,broker_order_id,client_order_id,ticker,side,quantity,price\n";
        return folder.string();
    }

    json order(const std::string& id, const std::string& client, const std::string& side, double filled, double average,
               const std::string& filledAt = "2026-12-18T15:00:00Z")
    {
        return {{"id", id}, {"client_order_id", client}, {"symbol", "WMT"}, {"side", side},
                {"filled_qty", std::to_string(filled)}, {"filled_avg_price", std::to_string(average)},
                {"filled_at", filledAt}, {"submitted_at", "2026-12-18T14:59:00Z"}, {"legs", nullptr}};
    }

    std::string read(const std::string& path)
    {
        std::ifstream file(path);
        std::stringstream text;
        text << file.rdbuf();
        return text.str();
    }
}

TEST(FillLedgerTests, ABuyThenASaleRealisesTheDifference)
{
    std::string folder = freshFolder("round_trip");
    FillLedger ledger(json::object(), TRADING_URL, folder);
    ledger.addOrders(json::array({order("2", "algo-2-1", "sell", 10, 105, "2026-12-18T16:00:00Z"),
                                  order("1", "algo-1-1", "buy", 10, 100)}));   // newest first, as Alpaca sends
    EXPECT_DOUBLE_EQ(ledger.realised(), 50);
    EXPECT_TRUE(ledger.holdings()["WMT"].quantity == 0);
}

TEST(FillLedgerTests, OtherProjectsOrdersAndUnfilledOrdersDontCount)
{
    std::string folder = freshFolder("others");
    FillLedger ledger(json::object(), TRADING_URL, folder);
    json unfilled = order("3", "algo-3-1", "sell", 0, 0);
    unfilled["filled_avg_price"] = nullptr;
    ledger.addOrders(json::array({order("1", "pipeline-7", "buy", 10, 100), unfilled}));
    EXPECT_DOUBLE_EQ(ledger.realised(), 0);
    EXPECT_TRUE(ledger.holdings()["WMT"].quantity == 0);
}

TEST(FillLedgerTests, EachFillIsRecordedOnceAsItGrows)
{
    std::string folder = freshFolder("partial");
    FillLedger ledger(json::object(), TRADING_URL, folder);
    ledger.addOrders(json::array({order("1", "algo-1-1", "buy", 4, 100)}));
    ledger.addOrders(json::array({order("1", "algo-1-1", "buy", 4, 100)}));    // asked again: nothing new
    ledger.addOrders(json::array({order("1", "algo-1-1", "buy", 10, 103)}));   // 6 more, averaging 105
    FillLedger::Holding held = ledger.holdings()["WMT"];
    EXPECT_DOUBLE_EQ(held.quantity, 10);
    EXPECT_NEAR(held.average, 103, 1e-9);
    std::string fills = read(folder + "/" + FillLedger::FILLS_FILE);
    EXPECT_NE(fills.find(",buy,6,105.0000"), std::string::npos);
}

TEST(FillLedgerTests, ABracketsStopLossLegCounts)
{
    std::string folder = freshFolder("legs");
    FillLedger ledger(json::object(), TRADING_URL, folder);
    json entry = order("1", "algo-1-1", "buy", 10, 100);
    json stop = order("1-stop", "some-alpaca-id", "sell", 10, 95, "2026-12-18T17:00:00Z");
    entry["legs"] = json::array({stop});
    ledger.addOrders(json::array({entry}));
    EXPECT_DOUBLE_EQ(ledger.realised(), -50);
}

TEST(FillLedgerTests, ShortsAndGoingThroughZero)
{
    std::string folder = freshFolder("short");
    FillLedger ledger(json::object(), TRADING_URL, folder);
    ledger.addOrders(json::array({order("1", "algo-1-1", "sell", 10, 100, "2026-12-18T15:00:00Z")}));
    ledger.addOrders(json::array({order("2", "algo-2-1", "buy", 15, 90, "2026-12-18T16:00:00Z")}));
    EXPECT_DOUBLE_EQ(ledger.realised(), 100);                 // covered 10 at 90 after selling at 100
    FillLedger::Holding held = ledger.holdings()["WMT"];
    EXPECT_DOUBLE_EQ(held.quantity, 5);                       // and 5 long at 90
    EXPECT_DOUBLE_EQ(held.average, 90);
    EXPECT_DOUBLE_EQ(ledger.unrealised({{"WMT", 92}}), 10);
}

TEST(FillLedgerTests, ARestartRebuildsTheBookFromFillsCsv)
{
    std::string folder = freshFolder("restart");
    {
        FillLedger ledger(json::object(), TRADING_URL, folder);
        ledger.addOrders(json::array({order("1", "algo-1-1", "buy", 10, 100)}));
    }
    FillLedger again(json::object(), TRADING_URL, folder);
    EXPECT_DOUBLE_EQ(again.holdings()["WMT"].quantity, 10);
    again.addOrders(json::array({order("1", "algo-1-1", "buy", 10, 100)}));   // already recorded
    EXPECT_DOUBLE_EQ(again.holdings()["WMT"].quantity, 10);
}

TEST(FillLedgerTests, TheFirstRunStartsFromThenAndIgnoresOlderOrders)
{
    fs::path folder = fs::temp_directory_path() / "fill_ledger_first_run";
    fs::remove_all(folder);
    FillLedger ledger(json::object(), TRADING_URL, folder.string());
    EXPECT_TRUE(fs::exists(folder / FillLedger::SINCE_FILE));
    ledger.addOrders(json::array({order("1", "algo-1-1", "buy", 10, 100)}));   // submitted in the past
    EXPECT_TRUE(ledger.holdings()["WMT"].quantity == 0);
}

TEST(FillLedgerTests, PnlCsvHasOneRowAMinute)
{
    std::string folder = freshFolder("pnl");
    FillLedger ledger(json::object(), TRADING_URL, folder);
    ledger.addOrders(json::array({order("1", "algo-1-1", "buy", 10, 100)}));
    ledger.recordPnl("2026-12-18 10:00:00", {{"WMT", 101}});
    ledger.recordPnl("2026-12-18 10:00:00", {{"WMT", 102}});   // the same minute: skipped
    ledger.recordPnl("2026-12-18 10:01:00", {{"WMT", 99}});
    std::string pnl = read(folder + "/" + FillLedger::PNL_FILE);
    EXPECT_EQ(pnl, "time,realised,unrealised,total\n2026-12-18 10:00:00,0.00,10.00,10.00\n"
                   "2026-12-18 10:01:00,0.00,-10.00,-10.00\n");
}
