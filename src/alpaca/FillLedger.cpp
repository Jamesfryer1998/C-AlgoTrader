#include "FillLedger.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <vector>
#include "AlpacaApi.hpp"
#include "../oms/OrderManagement.hpp"
#include "../util/MarketTime.hpp"

namespace fs = std::filesystem;

namespace
{
    const std::string PNL = "pnl";
    const std::string POLL_SECONDS = "poll_seconds";
    const std::string LOOKBACK_DAYS = "lookback_days";
    const int DEFAULT_POLL_SECONDS = 60;
    const int DEFAULT_LOOKBACK_DAYS = 7;

    // GET /v2/orders: newest first, a page at a time, a bracket's legs inside it
    const int PAGE_SIZE = 500;
    const int MOST_PAGES = 10;
    const std::string ID = "id", CLIENT_ORDER_ID = "client_order_id", SYMBOL = "symbol", SIDE = "side";
    const std::string FILLED_QUANTITY = "filled_qty", FILLED_PRICE = "filled_avg_price", FILLED_AT = "filled_at";
    const std::string SUBMITTED_AT = "submitted_at", LEGS = "legs", BUY = "buy", SELL = "sell";

    const std::string FILLS_HEADER = "time,broker_order_id,client_order_id,ticker,side,quantity,price";
    const std::string PNL_HEADER = "time,realised,unrealised,total";
    const size_t MINUTE_LENGTH = 16;   // "YYYY-MM-DD HH:MM"
    const int PRICE_DECIMALS = 4, PNL_DECIMALS = 2;
    const double NOTHING = 1e-9;       // a quantity this small is none
    const char SEPARATOR = ',';
    const size_t FILL_COLUMNS = 7;

    // Alpaca sends numbers as text ("35", "556.12"), or null before anything fills
    double number(const json& value)
    {
        if (value.is_number())
            return value.get<double>();
        if (value.is_string())
        {
            try
            {
                return std::stod(value.get<std::string>());
            }
            catch (const std::exception&)
            {
                return 0;
            }
        }
        return 0;
    }

    std::string text(const json& order, const std::string& key)
    {
        return order.contains(key) && order[key].is_string() ? order[key].get<std::string>() : std::string();
    }

    bool exists(const std::string& path)
    {
        std::error_code error;
        return fs::exists(path, error);
    }
}

FillLedger::FillLedger(const json& config, const std::string& tradingUrl, const std::string& recordsFolder,
                       std::shared_ptr<AlpacaClient> client)
    : client(client ? client : std::make_shared<AlpacaClient>()), tradingUrl(tradingUrl),
      fillsPath((fs::path(recordsFolder) / FILLS_FILE).string()),
      pnlPath((fs::path(recordsFolder) / PNL_FILE).string())
{
    json settings = config.value(PNL, json::object());
    pollEvery = std::chrono::seconds(settings.value(POLL_SECONDS, DEFAULT_POLL_SECONDS));
    lookbackDays = settings.value(LOOKBACK_DAYS, DEFAULT_LOOKBACK_DAYS);
    std::error_code error;
    fs::create_directories(recordsFolder, error);
    load();
}

// ---------- Fills from Alpaca ----------

std::string
FillLedger::ordersUrl(const std::string& until) const
{
    std::time_t after = std::max(since, std::time(nullptr) - lookbackDays * MarketTime::SECONDS_PER_DAY);
    std::string url = tradingUrl + AlpacaApi::ORDERS_PATH + "?status=all&nested=true&direction=desc&limit="
                      + std::to_string(PAGE_SIZE) + "&after=" + MarketTime::formatUtc(after);
    return until.empty() ? url : url + "&until=" + until;
}

void
FillLedger::pollIfDue(bool now)
{
    auto time = std::chrono::steady_clock::now();
    if (!now && polledOnce && time - lastPoll < pollEvery)
        return;
    lastPoll = time;
    polledOnce = true;

    std::string until;
    for (int page = 0; page < MOST_PAGES; page++)
    {
        HttpResult reply = client->get(ordersUrl(until));
        if (!reply.ok() || !reply.body.is_array())
        {
            std::cerr << "WARNING - Could not list Alpaca's orders for the P&L (" << reply.status << "): "
                      << reply.error << std::endl;
            return;
        }
        if (addOrders(reply.body) < static_cast<size_t>(PAGE_SIZE) || reply.body.empty())
            return;
        until = text(reply.body.back(), SUBMITTED_AT);   // older than this, next
    }
}

size_t
FillLedger::addOrders(const json& orders)
{
    if (!orders.is_array())
        return 0;
    std::vector<Fill> found;
    {
        std::lock_guard<std::mutex> guard(lock);
        for (const auto& order : orders)
        {
            std::string clientOrderId = text(order, CLIENT_ORDER_ID);
            if (clientOrderId.rfind(OrderManagement::CLIENT_ORDER_ID_PREFIX, 0) != 0)
                continue;   // another project's order
            std::time_t submitted = MarketTime::parseUtc(text(order, SUBMITTED_AT));
            if (submitted > 0 && submitted < since)
                continue;   // from before the ledger began
            addOrder(order, clientOrderId, found);
            if (order.contains(LEGS) && order[LEGS].is_array())
                for (const auto& leg : order[LEGS])   // the bracket's stop loss and take profit
                    addOrder(leg, clientOrderId, found);
        }
    }
    std::sort(found.begin(), found.end(), [](const Fill& a, const Fill& b) { return a.time < b.time; });
    std::lock_guard<std::mutex> guard(lock);
    for (const auto& fill : found)
    {
        apply(fill);
        save(fill);
    }
    return orders.size();
}

// A new fill: the order's filled quantity has grown since it was last recorded. The new part's price is
// worked out from Alpaca's average over everything filled so far. Caller holds lock.
void
FillLedger::addOrder(const json& order, const std::string& clientOrderId, std::vector<Fill>& found)
{
    std::string id = text(order, ID);
    double filled = number(order.value(FILLED_QUANTITY, json()));
    double average = number(order.value(FILLED_PRICE, json()));
    Seen& before = seen[id];
    if (id.empty() || filled <= before.quantity + NOTHING || average <= 0)
        return;
    double quantity = filled - before.quantity;
    double notional = filled * average;
    Fill fill;
    std::time_t filledAt = MarketTime::parseUtc(text(order, FILLED_AT));
    fill.time = MarketTime::toNewYorkTime(filledAt > 0 ? filledAt : std::time(nullptr));
    fill.orderId = id;
    fill.clientOrderId = clientOrderId;
    fill.ticker = text(order, SYMBOL);
    fill.buy = text(order, SIDE) == BUY;
    fill.quantity = quantity;
    fill.price = (notional - before.notional) / quantity;
    before = {filled, notional};
    found.push_back(fill);
}

// Into the average-cost book: adding to a position moves its average; reducing it realises P&L against the
// average; going through zero starts the other side at this price. Caller holds lock.
void
FillLedger::apply(const Fill& fill)
{
    double change = fill.buy ? fill.quantity : -fill.quantity;
    Holding& held = book[fill.ticker];
    bool adding = std::fabs(held.quantity) < NOTHING || (held.quantity > 0) == (change > 0);
    if (adding)
    {
        double quantity = held.quantity + change;
        held.average = (held.average * std::fabs(held.quantity) + fill.price * std::fabs(change)) / std::fabs(quantity);
        held.quantity = quantity;
        return;
    }
    double closing = std::min(std::fabs(change), std::fabs(held.quantity));
    realisedPnl += closing * (fill.price - held.average) * (held.quantity > 0 ? 1 : -1);
    double quantity = held.quantity + change;
    if (std::fabs(quantity) < NOTHING)
        held = Holding();
    else if ((quantity > 0) != (held.quantity > 0))
        held = {quantity, fill.price};   // through zero: the rest is a new position at this price
    else
        held.quantity = quantity;
}

// ---------- Files ----------

void
FillLedger::save(const Fill& fill) const
{
    bool fresh = !exists(fillsPath);
    std::ofstream file(fillsPath, std::ios::app);
    if (fresh)
        file << FILLS_HEADER << "\n";
    file << fill.time << SEPARATOR << fill.orderId << SEPARATOR << fill.clientOrderId << SEPARATOR << fill.ticker
         << SEPARATOR << (fill.buy ? BUY : SELL) << SEPARATOR << fill.quantity << SEPARATOR << std::fixed
         << std::setprecision(PRICE_DECIMALS) << fill.price << "\n";
}

// fills.csv rebuilds the book and what's been recorded of each order. Without one, the ledger starts now.
void
FillLedger::load()
{
    std::string sincePath = (fs::path(fillsPath).parent_path() / SINCE_FILE).string();
    if (!exists(fillsPath))
    {
        since = std::time(nullptr);
        std::ofstream(sincePath) << MarketTime::formatUtc(since) << "\n";
        std::ofstream(fillsPath) << FILLS_HEADER << "\n";
        return;
    }
    std::ifstream sinceFile(sincePath);
    std::string sinceText;
    std::getline(sinceFile, sinceText);
    since = std::max<std::time_t>(MarketTime::parseUtc(sinceText), 0);

    std::ifstream file(fillsPath);
    std::string line;
    std::getline(file, line);   // the header
    while (std::getline(file, line))
    {
        std::vector<std::string> cells;
        std::stringstream row(line);
        for (std::string cell; std::getline(row, cell, SEPARATOR);)
            cells.push_back(cell);
        if (cells.size() < FILL_COLUMNS)
            continue;
        Fill fill;
        fill.time = cells[0];
        fill.orderId = cells[1];
        fill.clientOrderId = cells[2];
        fill.ticker = cells[3];
        fill.buy = cells[4] == BUY;
        fill.quantity = number(cells[5]);
        fill.price = number(cells[6]);
        if (fill.quantity <= 0 || fill.price <= 0)
            continue;
        Seen& recorded = seen[fill.orderId];
        recorded.quantity += fill.quantity;
        recorded.notional += fill.quantity * fill.price;
        apply(fill);
    }
}

// ---------- P&L ----------

double
FillLedger::unrealisedLocked(const std::map<std::string, double>& lastPrices) const
{
    double total = 0;
    for (const auto& [ticker, held] : book)
    {
        auto price = lastPrices.find(ticker);
        if (price != lastPrices.end() && price->second > 0)
            total += held.quantity * (price->second - held.average);
    }
    return total;
}

void
FillLedger::recordPnl(const std::string& newYorkTime, const std::map<std::string, double>& lastPrices)
{
    std::string minute = newYorkTime.substr(0, MINUTE_LENGTH);
    double realisedNow = 0, unrealisedNow = 0;
    {
        std::lock_guard<std::mutex> guard(lock);
        if (minute == lastPnlMinute)
            return;
        lastPnlMinute = minute;
        realisedNow = realisedPnl;
        unrealisedNow = unrealisedLocked(lastPrices);
    }
    bool fresh = !exists(pnlPath);
    std::ofstream file(pnlPath, std::ios::app);
    if (fresh)
        file << PNL_HEADER << "\n";
    file << newYorkTime << std::fixed << std::setprecision(PNL_DECIMALS) << SEPARATOR << realisedNow << SEPARATOR
         << unrealisedNow << SEPARATOR << realisedNow + unrealisedNow << "\n";
}

double
FillLedger::realised() const
{
    std::lock_guard<std::mutex> guard(lock);
    return realisedPnl;
}

double
FillLedger::unrealised(const std::map<std::string, double>& lastPrices) const
{
    std::lock_guard<std::mutex> guard(lock);
    return unrealisedLocked(lastPrices);
}

std::map<std::string, FillLedger::Holding>
FillLedger::holdings() const
{
    std::lock_guard<std::mutex> guard(lock);
    return book;
}
