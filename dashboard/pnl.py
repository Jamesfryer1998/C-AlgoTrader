"""This trader's own P&L, counted from the last RESET P&L.

The live trader's FillLedger writes pnl.csv once a minute from what Alpaca actually filled of this trader's
orders: realised P&L, unrealised P&L (what's held marked at the last price) and their total. The Alpaca account is
shared with other projects, so its equity says nothing about this trader. RESET P&L saves where the total was
(pnl_reset.json in the live records), and everything shown counts from there.
"""

from __future__ import annotations

import json
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path

import pandas as pd

from . import metrics, records

RESET_FILE = "pnl_reset.json"          # {"at": New York time, "realised": ..., "unrealised": ..., "total": ...}
AT, REALISED, UNREALISED, TOTAL = "at", "realised", "unrealised", "total"
TIME_FORMAT = "%Y-%m-%d %H:%M:%S"


@dataclass
class Summary:
    """The P&L since the reset: in all, of which realised and the change in what's still open, and today's."""
    total: float
    realised: float
    unrealised: float
    today: float
    since: str            # when it was last reset ("" if never)


def reset_point(folder: Path) -> dict:
    """Where the P&L was last reset ({} if never: it counts from zero, the start of pnl.csv)."""
    point = records.read_json(folder / RESET_FILE)
    return point if AT in point else {}


def reset(folder: Path, now: datetime) -> str:
    """Count the P&L from zero from now. The records aren't touched: only where the count starts."""
    frame = records.pnl(folder)
    last = frame.iloc[-1] if not frame.empty else None
    point = {AT: now.astimezone(metrics.NEW_YORK).strftime(TIME_FORMAT),
             REALISED: float(last[REALISED]) if last is not None else 0.0,
             UNREALISED: float(last[UNREALISED]) if last is not None else 0.0,
             TOTAL: float(last[TOTAL]) if last is not None else 0.0}
    folder.mkdir(parents=True, exist_ok=True)
    (folder / RESET_FILE).write_text(json.dumps(point))
    return f"P&L reset: counting from zero from {point[AT]} New York time"


def since_reset(folder: Path) -> pd.DataFrame:
    """pnl.csv's rows since the reset, with `pnl`: the total P&L counted from the reset."""
    frame = records.pnl(folder)
    point = reset_point(folder)
    if point:
        frame = frame[frame["time"] >= point[AT]].copy()
    frame["pnl"] = frame[TOTAL] - float(point.get(TOTAL, 0.0))
    return frame.reset_index(drop=True)


def summary(folder: Path) -> Summary | None:
    """The P&L since the reset, or None if the trader hasn't written pnl.csv (an older trader, or a backtest)."""
    if records.pnl(folder).empty:
        return None
    point = reset_point(folder)
    frame = since_reset(folder)
    if frame.empty:
        return Summary(0.0, 0.0, 0.0, 0.0, point.get(AT, ""))
    last = frame.iloc[-1]
    before_today = frame[frame["day"] < last["day"]]
    today_start = float(before_today["pnl"].iloc[-1]) if not before_today.empty else 0.0
    return Summary(total=float(last["pnl"]),
                   realised=float(last[REALISED]) - float(point.get(REALISED, 0.0)),
                   unrealised=float(last[UNREALISED]) - float(point.get(UNREALISED, 0.0)),
                   today=float(last["pnl"]) - today_start,
                   since=point.get(AT, ""))


def daily(folder: Path) -> pd.DataFrame:
    """Each trading day's P&L since the reset: its last total against the day before's (or the reset)."""
    frame = since_reset(folder)
    if frame.empty:
        return pd.DataFrame(columns=["day", "pnl"])
    ends = frame.groupby("day", sort=True)["pnl"].last()
    return pd.DataFrame({"day": ends.index, "pnl": ends.diff().fillna(ends.iloc[0]).values})


def todays_curve(folder: Path, day: str) -> pd.DataFrame:
    """`day`'s P&L minute by minute from its start, as a time / equity frame for the equity chart."""
    frame = since_reset(folder)
    before = frame[frame["day"] < day]
    start = float(before["pnl"].iloc[-1]) if not before.empty else 0.0
    that_day = frame[frame["day"] == day]
    return pd.DataFrame({"time": that_day["time"], "equity": that_day["pnl"] - start, "day": that_day["day"]})
