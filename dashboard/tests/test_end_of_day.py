import os
from datetime import datetime, timezone

from dashboard import end_of_day, picks, records
from dashboard.trader import BacktestJob
from dashboard.tests.test_records_and_metrics import write_trades

DAY = "2026-11-10"                                                    # New York closes 21:00 UTC (winter)
AFTER_THE_CLOSE = datetime(2026, 11, 10, 21, 25, tzinfo=timezone.utc)   # bars all in from 21:20
DURING_THE_DAY = datetime(2026, 11, 10, 18, 0, tzinfo=timezone.utc)


class FakeControl:
    """TraderControl's backtest side, recording what was started instead of running the trader."""

    def __init__(self):
        self.jobs: dict[str, BacktestJob] = {}
        self.started = []

    def run_backtest(self, day, start, name=None):
        name = name or day
        self.started.append((name, start))
        self.jobs[name] = BacktestJob(day, start)
        return self.jobs[name]


class FakeScreen:
    def __init__(self):
        self.runs = 0
        self.then = None

    def running(self):
        return False

    def run(self, then=None):
        self.runs += 1
        self.then = then


class FakeTrader(FakeControl):
    """TraderControl with a live trader that's running (or not), recording restarts instead of doing them."""

    def __init__(self, running: bool):
        super().__init__()
        self.running = running
        self.restarts = 0

    def running_pid(self):
        return 4321 if self.running else None

    def restart(self):
        self.restarts += 1
        return "Restarting"


def traded(project, *days):
    write_trades(project.live_records, [(f"{day} 10:00:00", "KO", "buy", 1, 60, "sent") for day in days])
    (project.live_records / records.EQUITY_FILE).write_text(
        "time,equity\n" + "".join(f"{day} 09:30:00,99000\n" for day in days))


def backtested(project, day, at: datetime):
    folder = project.backtest_records(day)
    folder.mkdir(parents=True, exist_ok=True)
    (folder / records.EQUITY_FILE).write_text("time,equity\n")
    os.utime(folder / records.EQUITY_FILE, (at.timestamp(), at.timestamp()))


def test_bars_are_ready_twenty_minutes_after_the_new_york_close():
    assert end_of_day.bars_ready_at(DAY) == datetime(2026, 11, 10, 21, 20, tzinfo=timezone.utc)
    assert end_of_day.bars_ready_at("2026-07-10") == datetime(2026, 7, 10, 20, 20, tzinfo=timezone.utc)   # summer


def test_a_day_is_due_once_over_unless_backtested_since(project):
    traded(project, "2026-11-09", DAY)
    assert end_of_day.due_days(project, DURING_THE_DAY) == ["2026-11-09"]          # today isn't over
    assert end_of_day.due_days(project, AFTER_THE_CLOSE) == ["2026-11-09", DAY]    # oldest first

    backtested(project, "2026-11-09", datetime(2026, 11, 9, 22, 0, tzinfo=timezone.utc))   # after its close
    backtested(project, DAY, DURING_THE_DAY)                                               # stopped mid-day
    assert end_of_day.due_days(project, AFTER_THE_CLOSE) == [DAY]


def test_starts_one_backtest_at_a_time_as_live_started_the_day(project):
    traded(project, "2026-11-09", DAY)
    control = FakeControl()
    backtests = end_of_day.EndOfDayBacktests(project, control)

    assert backtests.check(AFTER_THE_CLOSE) == "2026-11-09"
    day, start = control.started[0]
    assert start.capital == 99000 and start.positions == []         # the live account's start that day
    assert backtests.check(AFTER_THE_CLOSE) is None                 # the first is still running

    control.jobs["2026-11-09"].state = "done"
    backtested(project, "2026-11-09", AFTER_THE_CLOSE)
    assert backtests.check(AFTER_THE_CLOSE) == DAY
    assert [day for day, _ in control.started] == ["2026-11-09", DAY]


def test_a_failed_backtest_is_tried_again_an_hour_later(project):
    traded(project, DAY)
    control = FakeControl()
    backtests = end_of_day.EndOfDayBacktests(project, control)
    backtests.check(AFTER_THE_CLOSE)
    control.jobs[DAY].state = "failed"

    assert backtests.check(AFTER_THE_CLOSE) is None                 # not straight away
    later = AFTER_THE_CLOSE + end_of_day.RETRY_AFTER
    assert backtests.check(later) == DAY


def saved_picks(project, run):
    folder = picks.picks_root(project) / run
    folder.mkdir(parents=True)
    (folder / picks.PICKS_PORTFOLIO).write_text('[{"ticker": "KO", "strategy": {"name": "RSI", "active": 1}}]')


def test_the_weeks_picks_are_backtested_after_the_live_one(project):
    traded(project, DAY)
    saved_picks(project, "2026-11-07")                                   # the Saturday before
    control = FakeControl()
    backtests = end_of_day.EndOfDayBacktests(project, control)

    assert backtests.check(AFTER_THE_CLOSE) == DAY                       # live's own portfolio first
    control.jobs[DAY].state = "done"
    backtested(project, DAY, AFTER_THE_CLOSE)
    assert backtests.check(AFTER_THE_CLOSE) == f"picks {DAY}"
    name, start = control.started[-1]
    assert start.capital == 99000 and start.positions == []              # live's money, starting flat
    assert start.portfolio == picks.portfolio_file(project, "2026-11-07")
    assert start.records == f"picks/backtest/{DAY}"
    assert "--portfolio" in start.arguments() and "--records" in start.arguments()


def test_no_picks_backtest_without_picks_from_before_the_day(project):
    traded(project, DAY)
    saved_picks(project, DAY)                       # screened that same day: not what the day would have traded
    assert end_of_day.due_picks_days(project, AFTER_THE_CLOSE) == []


def test_the_weekly_screen_starts_at_the_weekend_once(project):
    screen = FakeScreen()
    backtests = end_of_day.EndOfDayBacktests(project, FakeControl(), screen)
    friday = datetime(2026, 11, 13, 22, 0, tzinfo=timezone.utc)
    saturday_morning = datetime(2026, 11, 14, 7, 0, tzinfo=timezone.utc)
    assert backtests.check(friday) is None and screen.runs == 0
    assert backtests.check(saturday_morning) == "weekly screen" and screen.runs == 1
    saved_picks(project, "2026-11-14")
    assert not picks.weekend_screen_due(project, datetime(2026, 11, 15, 12, 0, tzinfo=timezone.utc))   # done
    assert picks.weekend_screen_due(project, datetime(2026, 11, 21, 7, 0, tzinfo=timezone.utc))        # next week


def weekend_with_the_box(project, ticked: bool, trader_running: bool = True):
    """The weekend screen started by the scheduler, then its run saved, with the box ticked or not."""
    screen, control = FakeScreen(), FakeTrader(trader_running)
    backtests = end_of_day.EndOfDayBacktests(project, control, screen)
    picks.set_auto_trade(project, ticked)
    assert backtests.check(datetime(2026, 11, 14, 7, 0, tzinfo=timezone.utc)) == "weekly screen"
    saved_picks(project, "2026-11-14-1")
    return screen, control


def test_unticked_the_weekend_picks_are_only_saved(project):
    screen, control = weekend_with_the_box(project, ticked=False)
    assert screen.then("2026-11-14-1") is None
    assert picks.loaded_run(project) is None and control.restarts == 0
    assert picks.last_auto_trade(project) == ""


def test_ticked_the_weekend_picks_are_traded_and_the_trader_restarted(project):
    screen, control = weekend_with_the_box(project, ticked=True)
    done = screen.then("2026-11-14-1")
    assert picks.loaded_run(project) == "2026-11-14-1" and control.restarts == 1
    assert done.endswith("Restarting") and done in picks.last_auto_trade(project)


def test_ticked_a_stopped_trader_is_left_stopped(project):
    screen, control = weekend_with_the_box(project, ticked=True, trader_running=False)
    done = screen.then("2026-11-14-1")
    assert picks.loaded_run(project) == "2026-11-14-1" and control.restarts == 0
    assert "left stopped" in done


def test_ticked_a_trader_holding_other_stocks_isnt_restarted(project):
    project.live_records.mkdir(parents=True, exist_ok=True)
    (project.live_records / records.POSITIONS_FILE).write_text("ticker,quantity,avg_price\nPEP,3,170\n")
    screen, control = weekend_with_the_box(project, ticked=True)
    done = screen.then("2026-11-14-1")
    assert picks.loaded_run(project) == "2026-11-14-1" and control.restarts == 0   # it switches once flat
    assert "PEP" in done and "Not restarted" in done


def test_a_day_whose_backtest_never_appears_doesnt_hold_up_the_rest(project):
    traded(project, "2026-11-09", DAY)
    control = FakeControl()
    backtests = end_of_day.EndOfDayBacktests(project, control)
    assert backtests.check(AFTER_THE_CLOSE) == "2026-11-09"
    control.jobs["2026-11-09"].state = "done"                       # finished, but made no backtest
    a_minute_later = AFTER_THE_CLOSE.replace(minute=AFTER_THE_CLOSE.minute + 1)
    assert backtests.check(a_minute_later) == DAY                   # the next day goes, not the same one again
    control.jobs[DAY].state = "done"
    backtested(project, DAY, a_minute_later)
    assert backtests.check(a_minute_later.replace(minute=a_minute_later.minute + 1)) != "2026-11-09"   # an hour


def test_the_night_session_belongs_to_the_next_trading_day(project):
    # 23/5: Sunday 20:00 is Monday's night; Friday 20:00 would be Monday's too, never a weekend day
    (project.live_records / records.EQUITY_FILE).write_text(
        "time,equity\n2026-12-13 20:00:00,99000\n2026-12-14 03:00:00,99010\n2026-12-14 15:00:00,99020\n"
        "2026-12-14 20:30:00,99030\n")
    assert list(records.equity(project.live_records)["day"]) == ["2026-12-14", "2026-12-14", "2026-12-14",
                                                                  "2026-12-15"]
