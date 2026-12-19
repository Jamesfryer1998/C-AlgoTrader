"""Figures the dashboard shows, worked out from the trader's records (see records.py)."""

from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime, time, timedelta, timezone

import pandas as pd

from . import records

try:
    from zoneinfo import ZoneInfo
    NEW_YORK = ZoneInfo("America/New_York")
except Exception:   # no time zone data: New York hours can't be worked out
    NEW_YORK = None

# Health
HEARTBEAT_STALE_SECONDS = 10       # the trader rewrites status.json every second while running
BAR_STALE_SECONDS = 150            # a minute bar per stock, plus Alpaca's few seconds of delay
RUNNING, STOPPED = "running", "stopped"

# Regular New York hours, when Alpaca's own clock isn't in status.json
MARKET_OPEN = time(9, 30)
MARKET_CLOSE = time(16, 0)
SATURDAY = 5

# Exposure: risk.json's defaults (src/risk/RiskEngine.hpp)
DEFAULT_MAX_STOCK_PERCENT = 20.0
DEFAULT_MAX_PORTFOLIO_PERCENT = 100.0
FIXED_SIZE = "FIXED_SIZE"

LATENCY_PERCENTILE = 0.95
SAME_QUANTITY = 1e-9


def parse_utc(text: str) -> datetime | None:
    try:
        return datetime.fromisoformat(str(text).replace("Z", "+00:00"))
    except ValueError:
        return None


def seconds_since(text: str, now: datetime) -> float | None:
    then = parse_utc(text)
    return (now - then).total_seconds() if then else None


def describe_duration(seconds: float) -> str:
    """e.g. 3725 -> "1h 2m", 95000 -> "1d 2h 23m", 40 -> "40s" """
    seconds = int(max(0, seconds))
    days, rest = divmod(seconds, 86400)
    hours, rest = divmod(rest, 3600)
    minutes, secs = divmod(rest, 60)
    if days:
        return f"{days}d {hours}h {minutes}m"
    if hours:
        return f"{hours}h {minutes}m"
    if minutes:
        return f"{minutes}m"
    return f"{secs}s"


# ---------- Health ----------

@dataclass
class Health:
    running: bool             # the trader is up and writing its status
    state: str                # starting / running / stopping / stopped, or "not running"
    heartbeat_age: float | None
    last_bar_age: float | None
    connected: bool
    warnings: list[str]


def health(status: dict, now: datetime, market_open: bool) -> Health:
    """Is the trader alive, connected and getting bars?"""
    if not status:
        return Health(False, "not running", None, None, False, [])
    state = status.get("state", STOPPED)
    heartbeat = seconds_since(status.get("updated_utc", ""), now)
    bar_age = seconds_since(status.get("last_bar_received_utc", ""), now)
    alive = state != STOPPED and heartbeat is not None and heartbeat < HEARTBEAT_STALE_SECONDS
    warnings = []
    if state != STOPPED and not alive:
        warnings.append("No heartbeat: the trader may have crashed")
    if alive and not status.get("connected", True):
        warnings.append("Stream disconnected (reconnecting)")
    if alive and market_open and (bar_age is None or bar_age > BAR_STALE_SECONDS):
        warnings.append("No bars recently: the feed may be stale")
    return Health(alive, state if alive or state == STOPPED else "not responding", heartbeat, bar_age,
                  bool(status.get("connected", True)), warnings)


# ---------- Market hours ----------

@dataclass
class MarketHours:
    is_open: bool
    label: str        # e.g. "Open, closes in 2h 5m"
    exact: bool       # from Alpaca's clock (knows holidays) rather than regular hours


def market_hours(status: dict, now: datetime) -> MarketHours:
    clock = status.get("market_clock", {}) if status else {}
    if clock.get("known"):
        is_open = bool(clock.get("is_open"))
        next_change = parse_utc(clock.get("next_close_utc" if is_open else "next_open_utc", ""))
        if next_change:
            # Alpaca's clock is from the last refresh (every 5 minutes): roll it on if a change has passed
            if next_change > now:
                return MarketHours(is_open, _describe(is_open, next_change - now), True)
    return _regular_hours(now)


def _describe(is_open: bool, until: timedelta) -> str:
    return f"{'Open, closes' if is_open else 'Closed, opens'} in {describe_duration(until.total_seconds())}"


def _regular_hours(now: datetime) -> MarketHours:
    if NEW_YORK is None:
        return MarketHours(False, "Market hours unknown", False)
    local = now.astimezone(NEW_YORK)
    open_today = local.replace(hour=MARKET_OPEN.hour, minute=MARKET_OPEN.minute, second=0, microsecond=0)
    close_today = local.replace(hour=MARKET_CLOSE.hour, minute=MARKET_CLOSE.minute, second=0, microsecond=0)
    weekday = local.weekday() < SATURDAY
    if weekday and open_today <= local < close_today:
        return MarketHours(True, _describe(True, _between(local, close_today)), False)
    next_open = open_today if weekday and local < open_today else open_today + timedelta(days=1)
    while next_open.weekday() >= SATURDAY:
        next_open += timedelta(days=1)
    return MarketHours(False, _describe(False, _between(local, next_open)), False)


def _between(earlier: datetime, later: datetime) -> timedelta:
    # In UTC: subtracting two New York times directly ignores a change of clocks between them
    return later.astimezone(timezone.utc) - earlier.astimezone(timezone.utc)


# ---------- Orders ----------

def latency(trades: pd.DataFrame) -> dict:
    """How long Alpaca took to answer each order sent: count, median, 95th percentile, max (milliseconds), and the
    medians of entries and of exits (an exit cancels the position's stop loss and take profit first, so it's a
    few requests: `exit_requests`), when the records say which is which."""
    sent = trades[(trades["status"] == records.SENT) & (trades["round_trip_ms"] > 0)]
    if sent.empty:
        return {"orders": 0, "median": None, "p95": None, "max": None, "entry": None, "exit": None,
                "exit_requests": None, "send": None}
    times = sent["round_trip_ms"]
    entries, exits = sent[sent["order_path"] == records.ENTRY], sent[sent["order_path"] == records.EXIT]
    send = sent["send_ms"].dropna()
    return {"orders": int(times.size), "median": float(times.median()),
            "p95": float(times.quantile(LATENCY_PERCENTILE)), "max": float(times.max()),
            "entry": float(entries["round_trip_ms"].median()) if len(entries) else None,
            "exit": float(exits["round_trip_ms"].median()) if len(exits) else None,
            "exit_requests": float(exits["requests"].median()) if len(exits) else None,
            "send": float(send[send > 0].median()) if (send > 0).any() else None}


def latency_by_day(trades: pd.DataFrame) -> pd.DataFrame:
    """latency() for each day with orders sent, newest first: to compare one change to the trader against the days
    before it."""
    rows = [{"day": day, **latency(day_trades)} for day, day_trades in trades.groupby("day")]
    frame = pd.DataFrame(rows)
    if frame.empty:
        return frame
    return frame[frame["orders"] > 0].sort_values("day", ascending=False).reset_index(drop=True)


# ---------- Exposure ----------

def exposure(status: dict, risk_config: dict) -> tuple[pd.DataFrame, dict]:
    """Each position's value and share of equity against the risk engine's caps, and the portfolio total."""
    risk = risk_config.get("risk", {})
    stock_cap = float(risk.get("max_stock_percent", DEFAULT_MAX_STOCK_PERCENT))
    portfolio_cap = float(risk.get("max_portfolio_percent", DEFAULT_MAX_PORTFOLIO_PERCENT))
    account = (status or {}).get("account", {})
    equity = float(account.get("equity") or (status or {}).get("estimate", {}).get("equity") or 0)

    rows = []
    for stock in (status or {}).get("stocks", []):
        position = stock.get("position", {})
        quantity = float(position.get("quantity", 0))
        if abs(quantity) < SAME_QUANTITY:
            continue
        value = float(position.get("market_value", quantity * stock.get("price", 0)))
        share = abs(value) / equity * 100 if equity > 0 else 0.0
        rows.append({"ticker": stock["ticker"], "quantity": quantity, "market_value": value,
                     "percent_of_equity": share, "cap_percent": stock_cap,
                     "unrealised_pnl": float(position.get("unrealised_pnl", 0))})
    frame = pd.DataFrame(rows, columns=["ticker", "quantity", "market_value", "percent_of_equity", "cap_percent",
                                        "unrealised_pnl"])
    total = float(frame["market_value"].abs().sum()) if not frame.empty else 0.0
    summary = {"equity": equity, "gross_exposure": total,
               "gross_percent": total / equity * 100 if equity > 0 else 0.0, "cap_percent": portfolio_cap,
               "engine": risk.get("name", FIXED_SIZE),
               "share_limit": risk_config.get("max_position_size") if risk.get("name", FIXED_SIZE) == FIXED_SIZE else None}
    return frame, summary


# ---------- Closed trades and days ----------

class PositionBook:
    """What we hold in each stock, replaying the orders that changed it through an average-cost book (as the
    trader's own P&L tracker does). Each order that closes or reduces a position gives a closed trade.

    A closed trade belongs to the strategy that opened the position: a stop loss or take profit filled at the
    broker shows up as a "broker" adjustment, but the trade is still that strategy's.
    """

    CLOSED_COLUMNS = ["day", "time", "ticker", "strategy", "quantity", "entry", "exit", "pnl", "return_percent"]

    def __init__(self):
        self.held: dict[str, tuple[float, float]] = {}   # ticker -> (quantity: + long / - short, average price)
        self.opened_by: dict[str, str] = {}              # ticker -> the strategy that opened what we hold
        self.closed: list[dict] = []

    def replay(self, trades: pd.DataFrame) -> "PositionBook":
        for trade in trades[trades["status"].isin(records.CHANGED_POSITION)].itertuples():
            self.apply(trade)
        return self

    def apply(self, trade) -> None:
        quantity = float(trade.quantity or 0)
        if quantity <= 0 or pd.isna(trade.price):
            return
        signed = quantity if trade.side == "buy" else -quantity
        current, average = self.held.get(trade.ticker, (0.0, 0.0))
        if current == 0 or (current > 0) == (signed > 0):
            total = abs(current) + quantity
            self.held[trade.ticker] = (current + signed, (abs(current) * average + quantity * trade.price) / total)
            if current == 0:
                self.opened_by[trade.ticker] = trade.strategy
            return
        closing = min(quantity, abs(current))
        direction = 1.0 if current > 0 else -1.0
        self.closed.append({"day": trade.day, "time": trade.time, "ticker": trade.ticker,
                            "strategy": self.opened_by.get(trade.ticker, trade.strategy), "quantity": closing,
                            "entry": average, "exit": float(trade.price),
                            "pnl": closing * (trade.price - average) * direction,
                            "return_percent": (trade.price - average) / average * 100 * direction if average else 0.0})
        left = current + (closing if signed > 0 else -closing)
        remaining = quantity - closing
        if remaining > 0:   # flipped from long to short (or back): this order opened the new position
            self.held[trade.ticker] = (remaining if signed > 0 else -remaining, float(trade.price))
            self.opened_by[trade.ticker] = trade.strategy
        else:
            self.held[trade.ticker] = (left, average if abs(left) > SAME_QUANTITY else 0.0)

    def open_positions(self) -> list[tuple[str, float, float]]:
        """(ticker, quantity, average price) of each position still held, by ticker."""
        return [(ticker, quantity, average) for ticker, (quantity, average) in sorted(self.held.items())
                if abs(quantity) > SAME_QUANTITY]

    def closed_trades(self) -> pd.DataFrame:
        return pd.DataFrame(self.closed, columns=self.CLOSED_COLUMNS)


def closed_trades(trades: pd.DataFrame) -> pd.DataFrame:
    """Each position closed (or reduced), with its P&L and the strategy that opened it (see PositionBook)."""
    return PositionBook().replay(trades).closed_trades()


def held_before(trades: pd.DataFrame, day: str) -> list[tuple[str, float, float]]:
    """(ticker, quantity, average price) of what we held going into `day`: every order before it, replayed."""
    return PositionBook().replay(trades[trades["day"] < day]).open_positions()


def equity_at_start(equity: pd.DataFrame, day: str) -> float | None:
    """The account's value at `day`'s first recorded minute (else its last value before that day)."""
    that_day = equity[equity["day"] == day]["equity"]
    if not that_day.empty:
        return float(that_day.iloc[0])
    before = equity[equity["day"] < day]["equity"]
    return float(before.iloc[-1]) if not before.empty else None


# ---------- Strategies ----------

STRATEGY_COLUMNS = ["strategy", "stocks", "orders_sent", "blocked", "rejected", "closed_trades", "win_rate_percent",
                    "pnl", "average_pnl", "best", "worst"]


def strategy_performance(trades: pd.DataFrame) -> pd.DataFrame:
    """One row per strategy over every recorded day: its orders and its closed trades' realised P&L. Best first.

    Positions still open aren't counted until they close. The broker's own adjustments aren't a strategy's orders.
    """
    closed = closed_trades(trades)
    orders = trades[trades["status"] != records.ADJUSTMENT]
    names = sorted(set(orders["strategy"].dropna()) | set(closed["strategy"].dropna()))
    rows = []
    for name in names:
        own = orders[orders["strategy"] == name]
        exits = closed[closed["strategy"] == name]
        rows.append({
            "strategy": name,
            "stocks": ", ".join(sorted(set(own["ticker"]) | set(exits["ticker"]))),
            "orders_sent": int((own["status"] == records.SENT).sum()),
            "blocked": int((own["status"] == records.BLOCKED).sum()),
            "rejected": int((own["status"] == records.REJECTED).sum()),
            **_closed_summary(exits),
        })
    frame = pd.DataFrame(rows, columns=STRATEGY_COLUMNS)
    return frame.sort_values("pnl", ascending=False).reset_index(drop=True)


def strategy_by_stock(trades: pd.DataFrame) -> pd.DataFrame:
    """Each strategy's closed trades on each stock: where it makes and loses money. Best first."""
    closed = closed_trades(trades)
    rows = [{"strategy": strategy, "ticker": ticker, **_closed_summary(exits)}
            for (strategy, ticker), exits in closed.groupby(["strategy", "ticker"])]
    frame = pd.DataFrame(rows, columns=["strategy", "ticker", "closed_trades", "win_rate_percent", "pnl",
                                        "average_pnl", "best", "worst"])
    return frame.sort_values("pnl", ascending=False).reset_index(drop=True)


def _closed_summary(exits: pd.DataFrame) -> dict:
    count = len(exits)
    return {"closed_trades": count,
            "win_rate_percent": float((exits["pnl"] > 0).mean() * 100) if count else None,
            "pnl": float(exits["pnl"].sum()),
            "average_pnl": float(exits["pnl"].mean()) if count else None,
            "best": float(exits["pnl"].max()) if count else None,
            "worst": float(exits["pnl"].min()) if count else None}


def day_history(trades: pd.DataFrame, equity: pd.DataFrame, own_pnl: pd.DataFrame | None = None) -> pd.DataFrame:
    """One row per trading day: the account's start and end, P&L, worst fall, orders, wins. Newest first.
    own_pnl (day, pnl): this trader's own P&L for the days it covers (pnl.daily, from Alpaca's real fills), used
    instead of the shared account's change in value; percent is then of the day's starting equity."""
    closed = closed_trades(trades)
    days = sorted(set(equity["day"]) | set(trades[trades["day"].str.len() == 10]["day"]))
    rows = []
    previous_close = None
    for day in days:
        curve = equity[equity["day"] == day]["equity"]
        orders = trades[trades["day"] == day]
        exits = closed[closed["day"] == day]
        start = previous_close if previous_close is not None else (float(curve.iloc[0]) if not curve.empty else None)
        end = float(curve.iloc[-1]) if not curve.empty else None
        peak = curve.cummax()
        rows.append({
            "day": day,
            "start_equity": start,
            "end_equity": end,
            "pnl": end - start if start is not None and end is not None else None,
            "pnl_percent": (end - start) / start * 100 if start and end is not None else None,
            "max_drawdown_percent": float(((peak - curve) / peak).max() * 100) if not curve.empty else None,
            "orders_sent": int((orders["status"] == records.SENT).sum()),
            "blocked": int((orders["status"] == records.BLOCKED).sum()),
            "rejected": int((orders["status"] == records.REJECTED).sum()),
            "closed_trades": int(len(exits)),
            "win_rate_percent": float((exits["pnl"] > 0).mean() * 100) if len(exits) else None,
            "realised_pnl": float(exits["pnl"].sum()) if len(exits) else 0.0,
        })
        if end is not None:
            previous_close = end
    if rows and own_pnl is not None and not own_pnl.empty:
        own = dict(zip(own_pnl["day"], own_pnl["pnl"]))
        for row in rows:
            if row["day"] in own:
                row["pnl"] = float(own[row["day"]])
                row["pnl_percent"] = row["pnl"] / row["start_equity"] * 100 if row["start_equity"] else None
    return pd.DataFrame(rows).iloc[::-1].reset_index(drop=True) if rows else pd.DataFrame(
        columns=["day", "start_equity", "end_equity", "pnl", "pnl_percent", "max_drawdown_percent", "orders_sent",
                 "blocked", "rejected", "closed_trades", "win_rate_percent", "realised_pnl"])
