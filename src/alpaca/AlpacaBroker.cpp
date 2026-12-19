#include "AlpacaBroker.hpp"
#include "AlpacaApi.hpp"
#include "../util/Log.hpp"
#include "../util/MarketTime.hpp"

#include <chrono>
#include <cmath>
#include <iomanip>
#include <cstdio>
#include <iostream>
#include <set>
#include <vector>

namespace
{
    const std::string UNKNOWN_STATUS = "?";

    // <data url>/v2/stocks/<SYMBOL>/trades/latest
    const std::string LATEST_TRADE_PATH = "/trades/latest";
    const int HTTP_FORBIDDEN = 403;
    const int HTTP_NOT_FOUND = 404;   // what Alpaca answers for a position we don't hold

    // How long orders stay working
    const std::string DAY_ORDER = "day";
    const std::string GOOD_TILL_CANCELLED = "gtc";   // stop losses must outlive the day to protect overnight

    // Order statuses that mean the order is still working (not filled, cancelled, rejected or expired)
    const std::set<std::string> WORKING_STATUSES = {"new", "accepted", "pending_new", "partially_filled",
                                                    "accepted_for_bidding", "pending_replace", "pending_cancel",
                                                    "calculated", "replaced"};

    // Shares can stay reserved for a moment after a cancel: Alpaca then rejects the exit with this message,
    // so try again shortly (rather than first polling until the cancels are confirmed)
    const std::string SHARES_STILL_RESERVED = "insufficient qty";
    const int EXIT_ATTEMPTS = 8;
    const std::chrono::milliseconds EXIT_RETRY_WAIT{100};
    // Still reserved after this many tries: the ids we cancelled weren't all of them (missing from a reply,
    // replaced since), so look up every open order for the stock and cancel those too
    const int RESERVED_TRIES_BEFORE_LOOKUP = 3;

    const std::string ENTRY_PATH = "entry";
    const std::string EXIT_PATH = "exit";

    // Less than this left after an exit counts as nothing (float rounding)
    const float NOTHING_LEFT = 1e-6f;

    const double CENTS_PER_DOLLAR = 100.0;
    const double PERCENT = 100.0;

    // config "around_the_clock" (the dashboard's 23/5 box)
    const std::string AROUND_THE_CLOCK = "around_the_clock";
    const std::string AROUND_THE_CLOCK_ON = "on";
    const std::string LIMIT_PERCENT = "limit_percent";
    const std::string CANCEL_UNFILLED_AFTER = "cancel_unfilled_after_seconds";
    const double DEFAULT_LIMIT_PERCENT = 0.2;
    const int DEFAULT_CANCEL_UNFILLED_SECONDS = 120;
    // Unfilled extended-hours orders are looked for this often (each look is a request per waiting order)
    const std::chrono::seconds STALE_ORDER_CHECK{15};
}

// Alpaca wants prices in cents (2 decimal places) for stocks over $1. Send them as text to avoid
// float noise like 181.2000045.
static std::string toPriceText(float price)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%.2f", std::round(price * CENTS_PER_DOLLAR) / CENTS_PER_DOLLAR);
    return text;
}

static std::string toQuantityText(float quantity)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%g", quantity);
    return text;
}

AlpacaBroker::AlpacaBroker(const json& config, std::shared_ptr<AlpacaClient> client)
    : client(client ? client : std::make_shared<AlpacaClient>())
{
    brokerName = "Alpaca";

    json alpaca = config.value("alpaca", json::object());
    tradingUrl = alpaca.value("trading_url", AlpacaApi::PAPER_TRADING_URL);
    dataUrl = alpaca.value("data_url", AlpacaApi::DATA_URL);
    feed = alpaca.value("data_feed", AlpacaApi::IEX_FEED);
    dryRun = alpaca.value("dry_run", false) || feed == AlpacaApi::TEST_FEED;

    json aroundTheClockSettings = config.value(AROUND_THE_CLOCK, json::object());
    aroundTheClock = aroundTheClockSettings.value(AROUND_THE_CLOCK_ON, false);
    extendedLimitPercent = aroundTheClockSettings.value(LIMIT_PERCENT, DEFAULT_LIMIT_PERCENT);
    cancelUnfilledAfter = std::chrono::seconds(aroundTheClockSettings.value(CANCEL_UNFILLED_AFTER,
                                                                              DEFAULT_CANCEL_UNFILLED_SECONDS));
}

int
AlpacaBroker::connect()
{
    if (!client->hasKeys())
    {
        std::cerr << "ERROR - Alpaca keys missing. In the project root run:\n"
                  << "  cp .env.example .env\n"
                  << "then put your paper trading keys from alpaca.markets into .env\n"
                  << "(run the app from the project root so it can find .env)" << std::endl;
        return 0;
    }

    HttpResult result = client->get(tradingUrl + AlpacaApi::ACCOUNT_PATH);
    if (!result.ok())
    {
        std::cerr << "ERROR - Could not reach Alpaca account at " << tradingUrl
                  << " (" << result.status << "): " << result.error << std::endl;
        return 0;
    }

    connectedAccount.status = result.body.value("status", UNKNOWN_STATUS);
    connectedAccount.cash = AlpacaApi::numberField(result.body, "cash");
    connectedAccount.buyingPower = AlpacaApi::numberField(result.body, "buying_power");

    Log::detail() << "Connected to Alpaca (" << tradingUrl << ")"
              << "\n  - Account status: " << result.body.value("status", "?")
              << "\n  - Cash:           $" << result.body.value("cash", "?")
              << "\n  - Buying power:   $" << result.body.value("buying_power", "?")
              << (dryRun ? "\n  - DRY RUN: orders will be printed, not sent" : "")
              << std::endl;
    return 1;
}

bool
AlpacaBroker::isPaper() const
{
    return tradingUrl == AlpacaApi::PAPER_TRADING_URL;
}

int
AlpacaBroker::disconnect()
{
    return 1; // REST is stateless, nothing to close
}

float
AlpacaBroker::getLatestPrice(std::string ticker)
{
    std::string url = dataUrl + AlpacaApi::STOCKS_PATH + ticker + LATEST_TRADE_PATH + "?feed=" + (feed == AlpacaApi::SIP_FEED ? AlpacaApi::SIP_FEED : AlpacaApi::IEX_FEED);
    HttpResult result = client->get(url);

    if (!result.ok() || !result.body.contains("trade"))
    {
        std::cerr << "WARNING - Could not get latest price for " << ticker << ": " << result.error << std::endl;
        return 0.0f;
    }
    return result.body["trade"].value("p", 0.0f);
}

json
AlpacaBroker::buildOrderJson(const Order& order)
{
    json body = {
        {"symbol", order.getTicker()},
        {"qty", toQuantityText(order.getQuantity())},
        {"side", order.isBuy() ? "buy" : "sell"},
        {"time_in_force", DAY_ORDER}
    };
    bool entry = !order.reducesPosition();

    if (order.isLimit())
    {
        body["type"] = "limit";
        body["limit_price"] = toPriceText(order.getPrice());
    }
    else if (order.isStop())
    {
        body["type"] = "stop";
        body["stop_price"] = toPriceText(order.getPrice());
    }
    else
    {
        body["type"] = "market";
    }

    // Our id, so Alpaca's order can be matched to the line in data/live/trades.csv
    if (!order.getClientOrderId().empty())
        body["client_order_id"] = order.getClientOrderId();

    // If the strategy set a stop loss and take profit, let Alpaca manage them for us (a "bracket"
    // order). They then trigger on Alpaca's servers even if this program is offline. Good till cancelled,
    // so the stop loss still protects a position held overnight. Entries only: Alpaca rejects brackets
    // that reduce a position.
    if (entry && order.getStopLossPrice() > 0 && order.getTakeProfitPrice() > 0)
    {
        body["order_class"] = "bracket";
        body["time_in_force"] = GOOD_TILL_CANCELLED;
        body["take_profit"] = {{"limit_price", toPriceText(order.getTakeProfitPrice())}};
        body["stop_loss"] = {{"stop_price", toPriceText(order.getStopLossPrice())}};
    }

    return body;
}

json
AlpacaBroker::buildProtectionJson(const Order& exitOrder)
{
    float remaining = std::fabs(exitOrder.getPositionBefore()) - exitOrder.getQuantity();
    if (!exitOrder.reducesPosition() || remaining <= NOTHING_LEFT || exitOrder.getStopLossPrice() <= 0
        || exitOrder.getTakeProfitPrice() <= 0)
        return json();

    // The exit order's levels were set as if it were a new entry its way, e.g. a BUY at 100 has its stop
    // loss at 95 and take profit at 110. The position that remains is the other way round (short), so its
    // stop goes as far above the price (105) and its target as far below (90).
    float price = exitOrder.getPrice();
    float stop = 2 * price - exitOrder.getStopLossPrice();
    float target = 2 * price - exitOrder.getTakeProfitPrice();
    return {
        {"symbol", exitOrder.getTicker()},
        {"qty", toQuantityText(remaining)},
        {"side", exitOrder.isBuy() ? "buy" : "sell"},   // same side as the exit: it closes the rest
        {"type", "limit"},
        {"time_in_force", GOOD_TILL_CANCELLED},
        {"order_class", "oco"},
        {"take_profit", {{"limit_price", toPriceText(target)}}},
        {"stop_loss", {{"stop_price", toPriceText(stop)}}}
    };
}

// The same order as a simple day order: no stop loss or take profit legs (with 23/5 on, LiveTrader runs them).
// Alpaca keeps a bracket's legs on the regular-hours venues, where they can't be cancelled overnight; their
// shares stay reserved, and a night exit is refused ("insufficient qty available").
json
AlpacaBroker::withoutBracket(json body)
{
    if (body.value("order_class", std::string()) != "bracket")
        return body;
    body.erase("order_class");
    body.erase("take_profit");
    body.erase("stop_loss");
    body["time_in_force"] = DAY_ORDER;
    return body;
}

json
AlpacaBroker::buildExtendedHoursJson(const Order& order, double limitPercent)
{
    double past = (order.isBuy() ? 1 : -1) * limitPercent / PERCENT;
    json body = {
        {"symbol", order.getTicker()},
        {"qty", toQuantityText(order.getQuantity())},
        {"side", order.isBuy() ? "buy" : "sell"},
        {"type", "limit"},
        {"limit_price", toPriceText(static_cast<float>(order.getPrice() * (1 + past)))},
        {"time_in_force", DAY_ORDER},
        {"extended_hours", true}
    };
    if (!order.getClientOrderId().empty())
        body["client_order_id"] = order.getClientOrderId();
    return body;
}

bool
AlpacaBroker::sendsExtendedHoursOrders() const
{
    return aroundTheClock && !MarketTime::isRegularSession(MarketTime::toNewYorkTime(std::time(nullptr)));
}

void
AlpacaBroker::rememberExtendedOrder(const std::string& ticker)
{
    std::lock_guard<std::mutex> guard(extendedOrdersLock);
    extendedOrders[ticker] = {lastReceipt.brokerOrderId, std::chrono::steady_clock::now()};
}

// An extended-hours order still working this long after it was sent is cancelled: the price it chased has gone
void
AlpacaBroker::cancelUnfilledExtendedOrders()
{
    auto now = std::chrono::steady_clock::now();
    if (now - lastStaleCheck < STALE_ORDER_CHECK)
        return;
    lastStaleCheck = now;
    std::vector<std::pair<std::string, std::string>> due;   // ticker, order id
    {
        std::lock_guard<std::mutex> guard(extendedOrdersLock);
        for (auto waiting = extendedOrders.begin(); waiting != extendedOrders.end();)
        {
            if (now - waiting->second.sent < cancelUnfilledAfter)
                ++waiting;
            else
            {
                due.push_back({waiting->first, waiting->second.id});
                waiting = extendedOrders.erase(waiting);
            }
        }
    }
    for (const auto& [ticker, id] : due)
    {
        HttpResult order = client->get(tradingUrl + AlpacaApi::ORDERS_PATH + "/" + id);
        if (!order.ok() || !isWorkingStatus(order.body.value("status", "")))
            continue;   // filled (or gone) already
        client->del(tradingUrl + AlpacaApi::ORDERS_PATH + "/" + id);
        std::cout << "Cancelled " << ticker << "'s extended-hours order: not filled within "
                  << cancelUnfilledAfter.count() << "s" << std::endl;
    }
}

bool
AlpacaBroker::isWorkingStatus(const std::string& status)
{
    return WORKING_STATUSES.count(status) > 0;
}

bool
AlpacaBroker::hasPendingOrder(const std::string& ticker)
{
    auto found = pendingOrderIds.find(ticker);
    if (found == pendingOrderIds.end() || dryRun)
        return false;

    HttpResult result = client->get(tradingUrl + AlpacaApi::ORDERS_PATH + "/" + found->second);
    if (!result.ok() || !result.body.is_object())
        return true;   // can't tell: safer to wait than to "correct" a position that's about to change

    if (isWorkingStatus(result.body.value("status", "")))
        return true;
    pendingOrderIds.erase(found);   // filled, cancelled, rejected or expired: the position is settled
    return false;
}

HttpResult
AlpacaBroker::counted(HttpResult result)
{
    lastReceipt.requests++;
    lastReceipt.connectMs += result.connectMs;
    return result;
}

// Keep the ids of the orders holding a position's shares: a bracket's legs, or an OCO re-protection and its leg
void
AlpacaBroker::rememberProtection(const std::string& ticker, const json& reply)
{
    if (!reply.is_object())
        return;
    std::vector<std::string> found;
    if (reply.value("order_class", "") == "oco")
        found.push_back(reply.value("id", ""));
    if (reply.contains("legs") && reply["legs"].is_array())
        for (const auto& leg : reply["legs"])
            if (leg.is_object() && !leg.value("id", "").empty())
                found.push_back(leg.value("id", ""));
    // No ids in the reply: leave it unknown, so the exit looks the open orders up instead
    if (!found.empty())
        protectionIds[ticker].insert(protectionIds[ticker].end(), found.begin(), found.end());
}

void
AlpacaBroker::cancelProtection(const std::string& ticker, bool lookUp)
{
    std::vector<std::string> ids;
    auto known = protectionIds.find(ticker);
    if (known != protectionIds.end() && !lookUp)
        ids = known->second;
    else
    {
        std::string listUrl = tradingUrl + AlpacaApi::ORDERS_PATH + "?status=open&symbols=" + ticker;
        HttpResult open = counted(client->get(listUrl));
        if (open.ok() && open.body.is_array())
            for (const auto& item : open.body)
                ids.push_back(item.value("id", ""));
    }
    // An order already filled or cancelled answers with an error: there was nothing to cancel, so carry on
    for (const auto& id : ids)
        if (!id.empty())
            counted(client->del(tradingUrl + AlpacaApi::ORDERS_PATH + "/" + id));
    protectionIds.erase(ticker);
    if (!ids.empty())
        std::cout << "Cancelled " << ticker << "'s stop loss / take profit (" << ids.size()
                  << " order(s)) so the exit can go through" << std::endl;
}

// Reduce or close a position: cancel the stop loss / take profit orders holding the shares, send a plain
// order, then re-protect whatever remains
int
AlpacaBroker::sendExit(Order& order, json body)
{
    auto started = std::chrono::steady_clock::now();
    lastReceipt.path = EXIT_PATH;
    cancelProtection(order.getTicker());

    HttpResult result;
    for (int attempt = 1; attempt <= EXIT_ATTEMPTS; attempt++)
    {
        result = counted(client->post(tradingUrl + AlpacaApi::ORDERS_PATH, body));
        lastReceipt.sendMs = result.totalMs;
        // Shares can stay reserved for a moment after a cancel: try again shortly
        bool reserved = result.status == HTTP_FORBIDDEN && result.error.find(SHARES_STILL_RESERVED) != std::string::npos;
        if (!reserved)
            break;
        if (attempt == RESERVED_TRIES_BEFORE_LOOKUP)
            cancelProtection(order.getTicker(), true);
        else
            client->wait(EXIT_RETRY_WAIT);
    }
    lastReceipt.roundTripMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();

    if (!result.ok())
    {
        lastReceipt.brokerStatus = REJECTED;
        lastReceipt.error = "HTTP " + std::to_string(result.status) + ": " + result.error;
        std::cerr << "ERROR - Alpaca rejected exit order (" << result.status << "): " << result.error
                  << "\n  Order sent: " << body.dump() << std::endl;
        return 0;
    }

    lastReceipt.brokerOrderId = result.body.value("id", "");
    lastReceipt.brokerStatus = result.body.value("status", "");
    pendingOrderIds[order.getTicker()] = lastReceipt.brokerOrderId;
    std::cout << "Exit sent to Alpaca: " << body.value("side", "") << " " << body.value("qty", "") << " "
              << order.getTicker() << " | id " << lastReceipt.brokerOrderId << " | status " << lastReceipt.brokerStatus
              << " | " << std::fixed << std::setprecision(1) << lastReceipt.roundTripMs << " ms" << std::endl;

    json protection = aroundTheClock ? json() : buildProtectionJson(order);   // 23/5: LiveTrader watches
    if (!protection.is_null())
    {
        HttpResult protect = client->post(tradingUrl + AlpacaApi::ORDERS_PATH, protection);
        if (protect.ok())
            rememberProtection(order.getTicker(), protect.body);
        if (protect.ok())
            std::cout << "Re-protected the remaining " << protection.value("qty", "") << " " << order.getTicker()
                      << ": stop " << protection["stop_loss"].value("stop_price", "") << ", target "
                      << protection["take_profit"].value("limit_price", "") << std::endl;
        else
            std::cerr << "WARNING - Could not place the stop loss / take profit for the remaining " << order.getTicker()
                      << " (" << protect.status << "): " << protect.error << std::endl;
    }
    return 1;
}

void
AlpacaBroker::keepConnectionWarm()
{
    if (dryRun)
        return;
    client->keepWarm(tradingUrl + AlpacaApi::CLOCK_PATH);
    cancelUnfilledExtendedOrders();
}

int
AlpacaBroker::placeOrder(Order order)
{
    bool extended = sendsExtendedHoursOrders();
    json body = extended ? buildExtendedHoursJson(order, extendedLimitPercent) : buildOrderJson(order);
    if (aroundTheClock && !extended)
        body = withoutBracket(body);   // 23/5: legs can't be cancelled at night, so a night exit would be refused
    lastReceipt = OrderReceipt();
    lastReceipt.orderClass = body.value("order_class", "simple");

    if (dryRun)
    {
        std::cout << "DRY RUN - would send order: " << body.dump() << std::endl;
        lastReceipt.brokerStatus = DRY_RUN;
        return 1;
    }

    if (order.reducesPosition())
    {
        int sent = sendExit(order, body);
        if (sent && extended)
            rememberExtendedOrder(order.getTicker());
        return sent;
    }

    auto started = std::chrono::steady_clock::now();
    lastReceipt.path = ENTRY_PATH;
    HttpResult result = counted(client->post(tradingUrl + AlpacaApi::ORDERS_PATH, body));
    lastReceipt.roundTripMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    lastReceipt.sendMs = result.totalMs;

    if (!result.ok())
    {
        lastReceipt.brokerStatus = REJECTED;
        lastReceipt.error = "HTTP " + std::to_string(result.status) + ": " + result.error;
        std::cerr << "ERROR - Alpaca rejected order (" << result.status << "): " << result.error
                  << "\n  Order sent: " << body.dump() << std::endl;
        return 0;
    }

    lastReceipt.brokerOrderId = result.body.value("id", "");
    lastReceipt.brokerStatus = result.body.value("status", "");
    pendingOrderIds[order.getTicker()] = lastReceipt.brokerOrderId;
    if (lastReceipt.orderClass == "bracket")
        rememberProtection(order.getTicker(), result.body);
    if (extended)
        rememberExtendedOrder(order.getTicker());

    std::cout << "Order sent to Alpaca: " << body.value("side", "") << " " << body.value("qty", "")
              << " " << order.getTicker()
              << " | id " << lastReceipt.brokerOrderId
              << " | status " << lastReceipt.brokerStatus
              << " | " << std::fixed << std::setprecision(1) << lastReceipt.roundTripMs << " ms" << std::endl;
    return 1;
}

Position
AlpacaBroker::getLatestPosition(std::string ticker)
{
    lastPositionReliable = true;
    lastPosition = json::object();

    if (dryRun)
        return Position(ticker, 0, 0);

    HttpResult result = client->get(tradingUrl + AlpacaApi::POSITIONS_PATH + "/" + ticker);

    if (result.status == HTTP_NOT_FOUND)
        return Position(ticker, 0, 0);

    if (!result.ok())
    {
        std::cerr << "WARNING - Could not get position for " << ticker << ": " << result.error << std::endl;
        lastPositionReliable = false;   // don't mistake a failed request for "we hold nothing"
        return Position(ticker, 0, 0);
    }
    lastPosition = result.body;

    float quantity = std::fabs(AlpacaApi::numberField(result.body, AlpacaApi::QUANTITY));
    if (result.body.value(AlpacaApi::SIDE, "") == AlpacaApi::SHORT)
        quantity = -quantity;

    float avgPrice = AlpacaApi::numberField(result.body, AlpacaApi::AVERAGE_PRICE);
    return Position(ticker, quantity, avgPrice);
}

AlpacaBroker::MarketClock
AlpacaBroker::getMarketClock()
{
    MarketClock clock;
    HttpResult result = client->get(tradingUrl + AlpacaApi::CLOCK_PATH);
    if (!result.ok() || !result.body.is_object())
        return clock;

    // {"is_open":false,"next_open":"2026-11-06T09:30:00-05:00","next_close":"2026-11-06T16:00:00-05:00",...}
    clock.isOpen = result.body.value("is_open", false);
    clock.nextOpen = MarketTime::parseUtc(result.body.value("next_open", ""));
    clock.nextClose = MarketTime::parseUtc(result.body.value("next_close", ""));
    clock.known = clock.nextOpen > 0 && clock.nextClose > 0;
    return clock;
}

AccountSnapshot
AlpacaBroker::getAccount()
{
    AccountSnapshot snapshot;
    if (dryRun)
        return snapshot;

    HttpResult result = client->get(tradingUrl + AlpacaApi::ACCOUNT_PATH);
    if (!result.ok())
        return snapshot;

    snapshot.available = true;
    snapshot.equity = AlpacaApi::numberField(result.body, "equity");
    snapshot.lastEquity = AlpacaApi::numberField(result.body, "last_equity");
    snapshot.cash = AlpacaApi::numberField(result.body, "cash");
    return snapshot;
}
