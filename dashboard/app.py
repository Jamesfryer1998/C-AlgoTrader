"""The trading dashboard: a Dash web page over the C++ trader's records, with start / stop / flatten.

    python -m dashboard            then open http://127.0.0.1:8050

It only listens on this computer (127.0.0.1): the page can start live trading with your Alpaca keys.
What each panel shows comes from views.py; this file only lays it out and wires the buttons.
The look (black, monospace, cyan-framed panels) is in assets/style.css.
"""

from __future__ import annotations

import argparse
import hashlib
import logging
import os
import time
from datetime import datetime, timezone

import dash_bootstrap_components as dbc
import pandas as pd
from dash import ALL, ClientsideFunction, Dash, Input, Output, State, ctx, dcc, html, no_update

from . import comparison, metrics, picks, records, report, research, server, views
from .end_of_day import EndOfDayBacktests
from .project import Project
from . import pnl, trader
from .trader import TraderControl

HOST = "127.0.0.1"   # this computer only
PORT = 8050
LIVE_REFRESH_MS = 2000
SLOW_REFRESH_MS = 15000
CLOCK_TICK_MS = 250        # in the browser only: the seconds turn over on time
BACKTEST_POLL_MS = 2000    # only while a backtest is running
MESSAGE_MS = 4000
LOG_LINES = 200
TITLE = "AlgoTrader"
REQUEST_LOGGER = "werkzeug"   # Flask's server prints a line for every request; errors only
FONTS = "https://fonts.googleapis.com/css2?family=JetBrains+Mono:wght@400;600&family=VT323&display=swap"
SEPARATOR = "◆"

GRAPH_CONFIG = {"displayModeBar": False}   # drag to zoom, double-click to zoom back out

LIVE, COMPARE, HISTORY, STRATEGIES, PICKS, REPORT, RESEARCH, SYSTEM = ("live", "compare", "history", "strategies",
                                                                       "picks", "report", "research", "system")
TABS = [(LIVE, "1 LIVE"), (COMPARE, "2 BACKTEST VS LIVE"), (HISTORY, "3 HISTORY"), (STRATEGIES, "4 STRATEGIES"),
        (PICKS, "5 PICKS"), (REPORT, "6 REPORT"), (RESEARCH, "7 RESEARCH"), (SYSTEM, "8 SYSTEM")]


# ---------- Building blocks ----------

def table(view: views.Table) -> html.Div:
    if not view.rows and view.empty:
        return html.Div(view.empty, className="empty")
    head = html.Thead(html.Tr([html.Th(column) for column in view.columns]))
    body = html.Tbody([html.Tr([html.Td(text, className=tone) for text, tone in row]) for row in view.rows])
    return html.Div(html.Table([head, body], className="data-table"), className="table-wrap")


def leaderboard(report_json: dict) -> html.Div:
    """The timing search: a line on how it went, each family's medians, then the best rules on development."""
    summary = views.leaderboard_summary(report_json)
    if not summary:
        return html.Div("NOT USED BY THIS STUDY", className="empty")
    picks = views.stock_picks_summary(report_json)
    if picks:   # the many-stocks search: rules that travel, then each stock's own pick
        return html.Div([html.Div(summary, className="muted"), table(views.families_table(report_json)),
                         table(views.travelling_rules_table(report_json)), html.Div(picks, className="muted"),
                         table(views.stock_picks_table(report_json))])
    return html.Div([html.Div(summary, className="muted"), table(views.families_table(report_json)),
                     table(views.leaderboard_table(report_json))])


def panel(number: int, title: str, body, extra=None, tall: bool = False) -> html.Div:
    """A cyan-framed box with its numbered title tab on the top edge, like '2 CHART'."""
    # `is None`, not `or`: a Dash component with no children is falsy, and `extra or ""` would drop it
    tab = html.Div([html.Span(f"{number} {title}".upper(), className="panel-tab"), "" if extra is None else extra],
                   className="panel-heading")
    return html.Div([tab, html.Div(body, className="panel-body")], className="panel tall" if tall else "panel")


def side_by_side(wide, side) -> dbc.Row:
    """Two columns, the same split on every tab (a chart, then the tables beside it) so boxes line up from tab to
    tab; the boxes in a row reach the same bottom edge (style.css)."""
    return dbc.Row([dbc.Col(wide, lg=WIDE_COLUMNS), dbc.Col(side, lg=SIDE_COLUMNS)], className="g-2")


def chart(figure: dict) -> dcc.Graph:
    return dcc.Graph(figure=figure, config=GRAPH_CONFIG, className="chart")


def graph(id_: str) -> dcc.Graph:
    """A chart whose figure a callback fills in (and later updates, keeping the viewer's zoom)."""
    return dcc.Graph(id=id_, config=GRAPH_CONFIG, className="chart")


def big_number(kpi: views.Kpi) -> html.Div:
    return html.Div([html.Div(kpi.value, className=f"big-number {kpi.tone}"),
                     html.Div(kpi.detail, className=f"big-detail {kpi.tone}")])


def event_list(events: list[tuple[str, str, str]]):
    if not events:
        return html.Div("NOTHING YET", className="empty")
    return [html.Div([html.Span(time, className="muted"), html.Span(stock, className="accent"), html.Span(text)],
                     className="event") for time, stock, text in events]


class SentParts:
    """What the browser shows already: a fingerprint of each part's data, kept in the page (a dcc.Store).

    A refresh sends only the parts whose data changed and leaves the rest alone, so the browser redraws less
    and a chart keeps the viewer's zoom. A reloaded page starts with none, so it gets everything.
    """

    def __init__(self, fingerprints: dict | None):
        self.fingerprints = dict(fingerprints or {})

    def update(self, part: str, data, render):
        """render(data) if `part`'s data changed since the browser last got it, else Dash's no_update."""
        fingerprint = hashlib.sha1(repr(data).encode()).hexdigest()
        if self.fingerprints.get(part) == fingerprint:
            return no_update
        self.fingerprints[part] = fingerprint
        return render(data)


def segments(parts: list) -> list:
    """Status-bar pieces with a ◆ between them."""
    spaced = []
    for part in parts:
        if spaced:
            spaced.append(html.Span(SEPARATOR, className="sep"))
        spaced.append(part)
    return spaced


def kpi_segment(kpi: views.Kpi) -> html.Span:
    return html.Span([html.Span(kpi.title.upper(), className="label"), html.Span(kpi.value, className=kpi.tone)],
                     title=kpi.detail, className="segment")


def key(label: str, id_: str, tone: str) -> html.Button:
    return html.Button(label, id=id_, className=f"key {tone}", n_clicks=0)


def confirm(id_: str, title: str, body: str, button: str, tone: str,
            also: tuple[str, str, str] | None = None) -> dbc.Modal:
    """A yes/no box: CANCEL and `button` (id <id_>-confirm), and `also` (label, id suffix, tone) between them."""
    keys = [key("CANCEL", f"{id_}-cancel", views.MUTED)]
    if also:
        label, suffix, also_tone = also
        keys.append(key(label.upper(), f"{id_}-{suffix}", also_tone))
    keys.append(key(button.upper(), f"{id_}-confirm", tone))
    return dbc.Modal([html.Div(title.upper(), className="panel-tab"),
                      html.Div(body, id=f"{id_}-body", className="modal-text"),
                      html.Div(keys, className="modal-keys")],
                     id=f"{id_}-modal", is_open=False, centered=True, content_class_name="terminal-modal")


# ---------- Layout ----------

WIDE_COLUMNS, SIDE_COLUMNS = 7, 5   # of Bootstrap's 12: every tab's chart and the tables beside it
REPORT_CHARTS = ["growth", "drawdown", "monthly", "daily", "distribution", "qq", "rolling"]
LOADED = "LOADED"
ALL_STRATEGIES = "ALL STRATEGIES"
TRADE_PICKS = "trade-picks"   # each saved run's "Trade these" button: {"type": TRADE_PICKS, "run": its folder}
RESTART_LATER = "later"       # TRADE THESE's other choice: the running trader switches once it's closed and flat
AROUND_THE_CLOCK_LABEL = "23/5"   # trade outside regular hours too (the trader reads it when it starts)
AROUND_THE_CLOCK_HELP = ("23/5: also trade 20:00-04:00 and the early and late hours. Orders outside 09:30-16:00 are "
                         "extended-hours limit orders (cancelled if not filled in 2 minutes); night prices come from "
                         "Alpaca's free overnight quotes; positions are held overnight and closed at Friday's close "
                         "(or before a holiday); the trader runs stop losses and targets itself outside regular "
                         "hours. Takes effect at the next START.")
AUTO_TRADE_LABEL = "USE PICKS"   # trade the weekend screen's picks and restart the trader when it finishes


def trade_picks_button(run: str) -> html.Button:
    return html.Button("TRADE THESE", id={"type": TRADE_PICKS, "run": run}, className=f"key {views.POSITIVE}",
                       n_clicks=0)


def screened_note(project: Project, run: str) -> str:
    """"  SCALP ONLY" for a run limited to some strategies, else nothing."""
    only = picks.screened_with(project, run)
    return f"  {' + '.join(only)} ONLY" if only else ""


def picks_heading(project: Project, run: str, loaded: str | None) -> list:
    """A run's note (if it was limited to some strategies), and TRADE THESE, or LOADED if they're what's traded."""
    action = html.Span(LOADED, className=f"loaded {views.POSITIVE}") if run == loaded else trade_picks_button(run)
    return [html.Span(screened_note(project, run).strip(), className="panel-note"), action]


def current_picks(project: Project) -> html.Div:
    """The stocks and strategies the trader's next Start trades: config/strategy.json's, or a chosen week's."""
    source = html.Span(f"{LOADED}  {picks.next_portfolio(project)}", className=f"loaded {views.POSITIVE}")
    return html.Div([html.Div(source, className="picks-heading"), table(views.portfolio_table(project))])


def picks_runs() -> html.Div:
    """Any saved run (newest first, searchable by date, #id or name), its picks, and a name for it."""
    choose = html.Div([dbc.Select(id="picks-run-select", className="day-picker run-picker"),
                       dbc.Input(id="picks-run-search", placeholder="SEARCH", debounce=True,
                                 className="day-picker run-search")], className="controls")
    name = html.Div([dbc.Input(id="picks-run-name", placeholder="NAME THIS RUN", maxLength=picks.NAME_LENGTH,
                               debounce=False, className="day-picker run-name"),
                     key("SAVE NAME", "picks-run-name-save", views.MUTED),
                     html.Span(id="picks-run-named", className="muted")], className="controls")
    auto = html.Div([dbc.Checkbox(id="auto-trade", label=AUTO_TRADE_LABEL, value=False, className="auto-trade"),
                     html.Span(id="auto-trade-last", className="muted")], className="controls")
    return html.Div([choose, html.Div(id="picks-table"), name, auto])


def picks_tab() -> html.Div:
    """The weekly screen's suggested portfolio, backtested each traded day next to live (picks.py)."""
    controls = html.Div([dbc.Select(id="screen-strategy", className="day-picker source-picker"),
                         key("RUN SCREEN NOW", "run-screen", views.WARNING),
                         html.Div(html.Div(id="screen-bar", className="progress-fill"), className="progress-track"),
                         html.Span(id="screen-status", className="muted")], className="controls")
    portfolio = html.Div([html.Span(id="portfolio-status", className="portfolio-line"),
                          key("BACK TO CONFIG/STRATEGY.JSON", "trade-config", views.MUTED)], className="controls")
    return html.Div([
        controls,
        portfolio,
        html.Div(id="picks-stats", className="stat-line"),
        side_by_side(panel(1, "P&L added up: live vs picks", graph("picks-pnl")),
                     [panel(2, "Picks runs", picks_runs(),
                            extra=html.Div(id="picks-run", className="panel-actions")),
                      panel(3, "Current picks", html.Div(id="current-picks"))]),
        panel(4, "Day by day", html.Div(id="picks-days")),
        html.Div("Each weekend the screen tunes every strategy on every stock on about three years of 1-minute "
                 "bars and keeps up to five that held up in both the training years and the final month it never "
                 "saw, and beat buying and holding that stock (fewer when fewer pass). After each traded day's "
                 "close, those picks are backtested on the day from the live account's money, starting flat. "
                 "Every run is kept, numbered (#id), and can be named; pick one from the list or search for it. "
                 "TRADE THESE makes a run's picks the trader's portfolio (saved as data/portfolio.json, so "
                 "deploys don't undo it): restart the trader to trade them now, or a running one switches once "
                 "the market's closed and it holds nothing. With USE PICKS (under Picks runs) ticked, the weekend "
                 "screen's picks are traded as soon as they're saved and a running trader is restarted onto them "
                 "(not if it holds stocks they don't trade: it then switches once it holds nothing; a stopped "
                 "trader stays stopped). config/strategy.json itself is never changed.",
                 className="empty"),
    ], id="picks-tab", style={"display": "none"})


def report_tab() -> html.Div:
    """A tear sheet of one equity curve, the live account's or a backtest's, day by day."""
    controls = html.Div([html.Span("SOURCE", className="label"),
                         dbc.Select(id="report-source", className="day-picker source-picker")], className="controls")
    rolling = f"Rolling {report.ROLLING_DAYS} days"
    return html.Div([
        controls,
        html.Div(id="report-stats", className="stat-line"),
        side_by_side(panel(1, "Return since the start", graph("report-growth")),
                     panel(2, "Monthly returns", graph("report-monthly"))),
        side_by_side(panel(3, "Drawdown from the high", graph("report-drawdown")),
                     panel(4, "Distribution of daily returns", graph("report-distribution"))),
        side_by_side(panel(5, "Daily returns", graph("report-daily")),
                     panel(6, "Normal distribution Q-Q", graph("report-qq"))),
        panel(7, rolling, graph("report-rolling")),
    ], id="report-tab", style={"display": "none"})


def research_tab() -> html.Div:
    """Each study's backtest against random picks, with its pass marks (research.py, config/morning.json and
    config/pairs.json)."""
    studies = [{"label": study.title.upper(), "value": study.key} for study in research.STUDIES.values()]
    controls = html.Div([dbc.Select(id="research-study", options=studies, value=research.MORNING.key,
                                    className="day-picker source-picker"),
                         key("RUN RESEARCH", "run-research", views.WARNING),
                         key("OPEN THE HOLDOUT", "research-holdout", views.NEGATIVE),
                         key("CLEAR RESULTS", "research-clear", views.MUTED),
                         html.Div(html.Div(id="research-bar", className="progress-fill"), className="progress-track"),
                         html.Span(id="research-status", className="muted")], className="controls")
    return html.Div([
        controls,
        html.Div(id="research-stats", className="stat-line"),
        side_by_side(panel(1, "Return since the start", graph("research-chart"),
                           extra=dbc.Select(id="research-variant", className="day-picker source-picker")),
                     [panel(2, "Step 1: moves against costs", html.Div(id="research-moves")),
                      panel(3, "Gates", html.Div(id="research-gates"))]),
        panel(4, "Every rule, every period", html.Div(id="research-results")),
        panel(5, "The search: every rule ranked on development", html.Div(id="research-leaderboard")),
        html.Div("Each study trades its idea with fixed rules (config/<study>.json) next to the same rules on random "
                 "picks and SPY bought and held. The timing search tries thousands of rules, ranks them on development "
                 "alone by what their timing added over holding SPY as much of the time without it (edge), and only "
                 "its finalists (*) are shown in validation, against random timings of themselves. Development and "
                 "validation are looked at as often as you like; the holdout only once, at the end, with OPEN THE "
                 "HOLDOUT. CLEAR RESULTS deletes the reports, not the downloaded data or the holdout records. Nothing "
                 "here trades: it's research.", className="empty"),
    ], id="research-tab", style={"display": "none"})


def layout() -> html.Div:
    status_bar = html.Div([
        html.Div([html.Div(segments([html.Span(TITLE.upper(), className="brand"), html.Span(id="mode"),
                                     html.Span(id="state"), html.Span(id="market"), html.Span(id="clock-ny"),
                                     html.Span(id="clock-local")]), className="bar-left"),
                  html.Div([html.Div(dbc.Checkbox(id="around-the-clock", label=AROUND_THE_CLOCK_LABEL, value=False,
                                                  className="around-the-clock"), id="around-the-clock-box"),
                            key("START", "start", views.POSITIVE), key("STOP", "stop", views.MUTED),
                            key("FLATTEN", "flatten", views.NEGATIVE),
                            key("RESET P&L", "reset-pnl", views.MUTED)], className="bar-keys")], className="bar-line"),
        html.Div(id="kpis", className="bar-line kpi-line"),
    ], className="status-bar")

    tabs = dbc.Tabs([dbc.Tab(label=label, tab_id=tab) for tab, label in TABS], id="tabs", active_tab=LIVE,
                    className="terminal-tabs")

    compare_controls = html.Div([
        html.Span("DAY", className="label"),
        dbc.Select(id="compare-day", className="day-picker"),
        key("RUN BACKTEST", "run-backtest", views.WARNING),
    ], className="controls")

    live_tab = html.Div([
        side_by_side(panel(1, "Equity today", graph("live-equity"), tall=True),
                     [panel(2, "P&L today", html.Div(id="live-pnl")),
                      panel(3, "Positions", html.Div(id="live-positions"))]),
        side_by_side(panel(4, "Tape", html.Div(id="live-tape")),
                     [panel(5, "Strategies", html.Div(id="live-strategies")),
                      panel(6, "Events", html.Div(id="live-events", className="events"))]),
    ], id="live-tab")

    history_tab = html.Div([
        html.Div(id="history-stats", className="stat-line"),
        side_by_side(panel(1, "Daily P&L", graph("history-daily")), panel(2, "Days", html.Div(id="history-days"))),
        panel(3, "One day", graph("history-day-equity"), extra=dbc.Select(id="history-day", className="day-picker")),
    ], id="history-tab", style={"display": "none"})

    strategies_tab = html.Div([
        side_by_side(panel(1, "Realised P&L by strategy", graph("strategies-pnl")),
                     panel(2, "By stock", html.Div(id="strategies-by-stock"))),
        panel(3, "Strategies, every recorded day", html.Div(id="strategies-table")),
        html.Div("Realised P&L of closed trades only, each credited to the strategy that opened it "
                 "(stop losses and take profits filled at the broker included).", className="empty"),
    ], id="strategies-tab", style={"display": "none"})

    return html.Div([
        status_bar,
        html.Div(id="warnings"),
        html.Div(id="message"),
        tabs,
        live_tab,
        html.Div([compare_controls, html.Div(id="compare-body")], id="compare-tab", style={"display": "none"}),
        history_tab,
        strategies_tab,
        picks_tab(),
        report_tab(),
        research_tab(),
        html.Div(id="system-tab", style={"display": "none"}),
        confirm("start", "Start trading", "", "Start", views.POSITIVE),
        confirm("trade-picks", "Trade these picks", "", "Trade them and restart now", views.POSITIVE,
                also=("Trade them", RESTART_LATER, views.MUTED)),
        dcc.Store(id="trade-picks-choice"),
        dcc.Store(id="portfolio-loaded"),   # changes when TRADE THESE or BACK TO CONFIG changes what's loaded
        confirm("research-clear", "Clear research results",
                "Delete every study's report, trades and log? The downloaded bars stay, so a rerun doesn't download "
                "again, and so do the holdout records.", "Clear them", views.NEGATIVE),
        confirm("research-holdout", "Open the holdout",
                "Backtest the final year too? It's meant to be looked at once, when the rules are settled: the first "
                "time is recorded, and after that its result no longer counts as an unseen test.", "Open it",
                views.NEGATIVE),
        confirm("reset-pnl", "Reset P&L",
                "Count this trader's P&L from zero from now? Its trades and fills stay in the records; only where "
                "the P&L, today's P&L and the daily history count from changes.", "Reset", views.NEGATIVE),
        confirm("flatten", "Flatten and stop",
                "Send an order closing every position at market, then stop the trader?", "Flatten", views.NEGATIVE),
        dcc.Interval(id="fast", interval=LIVE_REFRESH_MS),
        dcc.Interval(id="slow", interval=SLOW_REFRESH_MS),
        dcc.Interval(id="clock-tick", interval=CLOCK_TICK_MS),
        dcc.Interval(id="backtest-poll", interval=BACKTEST_POLL_MS, disabled=True),
        dcc.Store(id="live-sent"),
        dcc.Store(id="history-sent"),
        dcc.Store(id="strategies-sent"),
        dcc.Store(id="report-sent"),
        dcc.Store(id="picks-sent"),
        dcc.Store(id="research-sent"),
    ], className="page")


# ---------- The app ----------

def create_app(project: Project, end_of_day_backtests: bool = False) -> Dash:
    """end_of_day_backtests: backtest each day live traded once it's over (end_of_day.py), as the server does."""
    control = TraderControl(project)
    screen = picks.ScreenControl(project)
    studies = {key: research.ResearchControl(project, study) for key, study in research.STUDIES.items()}
    if end_of_day_backtests:
        EndOfDayBacktests(project, control, screen).start()
    app = Dash(__name__, title=TITLE, update_title=None, external_stylesheets=[dbc.themes.BOOTSTRAP, FONTS],
               suppress_callback_exceptions=True)
    app.layout = layout

    # The clocks tick in the browser (assets/clock.js)
    app.clientside_callback(ClientsideFunction("clock", "tick"), Output("clock-ny", "children"),
                            Output("clock-local", "children"), Input("clock-tick", "n_intervals"))

    def now() -> datetime:
        return datetime.now(timezone.utc)

    def live_day():
        folder = project.live_records
        status, trades, equity = records.status(folder), records.trades(folder), records.equity(folder)
        return status, trades, equity, views.today(status, trades, equity)

    @app.callback(*[Output(f"{tab}-tab", "style") for tab, _ in TABS], Input("tabs", "active_tab"))
    def show_tab(active):
        return [{"display": "block" if tab == active else "none"} for tab, _ in TABS]

    @app.callback(Output("mode", "children"), Output("mode", "className"),
                  Output("state", "children"), Output("state", "className"),
                  Output("market", "children"), Output("kpis", "children"), Output("warnings", "children"),
                  Output("start", "disabled"), Output("stop", "disabled"), Output("flatten", "disabled"),
                  Output("live-equity", "figure"), Output("live-pnl", "children"), Output("live-positions", "children"),
                  Output("live-tape", "children"), Output("live-strategies", "children"),
                  Output("live-events", "children"), Output("live-sent", "data"),
                  Input("fast", "n_intervals"), Input("tabs", "active_tab"), State("live-sent", "data"))
    def refresh_live(_, active, sent_before):
        """The status bar, and the Live tab when it's showing: one read of the records for both."""
        status, trades, equity, day = live_day()
        sent = SentParts(sent_before)
        head = views.header(project, status, now())
        own = pnl.summary(project.live_records)
        kpis = views.live_kpis(status, trades, day, own)
        header = (head.mode.upper(), head.mode_tone, head.state.upper(), head.state_tone, head.market.upper(),
                  sent.update("kpis", [k for k in kpis if k.title != views.TODAY_KPI],
                              lambda bar: segments([kpi_segment(k) for k in bar])),
                  sent.update("warnings", head.warnings,
                              lambda texts: [html.Div(f"! {text}", className="warning-line") for text in texts]),
                  head.running, not head.running, not head.running)
        if active != LIVE:   # the hidden tab keeps what it shows, and catches up when it's opened again
            return (*header, *[no_update] * 6, sent.fingerprints)

        if own is not None:   # this trader's own P&L today, not the shared account's value
            todays_curve, curve_name = pnl.todays_curve(project.live_records, day), "P&L"
        else:
            todays_curve, curve_name = equity[equity["day"] == day], "Equity"
        live = (sent.update("equity", (day, curve_name, todays_curve.values.tolist()),
                            lambda _: views.equity_figure([(curve_name, todays_curve, views.LIVE_COLOUR)], day)),
                sent.update("pnl", next(k for k in kpis if k.title == views.TODAY_KPI), big_number),
                sent.update("positions", views.positions_table(status, project.risk), table),
                sent.update("tape", views.trades_table(trades, day), table),
                sent.update("strategies", views.strategy_table(status), table),
                sent.update("events", views.events(status), event_list))
        return (*header, *live, sent.fingerprints)

    # ----- Start / stop / flatten -----

    @app.callback(Output("start-modal", "is_open"), Output("start-body", "children"),
                  Output("start-confirm", "className"),
                  Input("start", "n_clicks"), Input("start-cancel", "n_clicks"), Input("start-confirm", "n_clicks"),
                  prevent_initial_call=True)
    def toggle_start(*_):
        if ctx.triggered_id != "start":
            return False, no_update, no_update
        warning = "This account trades REAL MONEY. " if project.is_real_money else ""
        hours = ("23/5 is ON: it also trades outside regular hours and holds positions overnight. "
                 if trader.around_the_clock_on(project) else "")
        body = f"{warning}{hours}Start the trader ({project.describe_mode()}), as config/general.json says?"
        return True, body, f"key {views.NEGATIVE if project.is_real_money else views.POSITIVE}"

    @app.callback(Output("around-the-clock", "value"), Output("around-the-clock-box", "title"),
                  Input("slow", "n_intervals"), Input("around-the-clock", "value"))
    def around_the_clock(_, ticked):
        """The 23/5 box: saved for the trader's next start; its tooltip says if the running trader differs."""
        if ctx.triggered_id == "around-the-clock":
            trader.set_around_the_clock(project, bool(ticked))
        on = trader.around_the_clock_on(project)
        running = trader.running_around_the_clock(records.status(project.live_records)) if control.running_pid() \
            else None
        differs = "" if running is None or running == on else \
            f" The running trader started with 23/5 {'ON' if running else 'OFF'}: restart it to change that."
        return on, AROUND_THE_CLOCK_HELP + differs

    @app.callback(Output("flatten-modal", "is_open"),
                  Input("flatten", "n_clicks"), Input("flatten-cancel", "n_clicks"),
                  Input("flatten-confirm", "n_clicks"), prevent_initial_call=True)
    def toggle_flatten(*_):
        return ctx.triggered_id == "flatten"

    @app.callback(Output("reset-pnl-modal", "is_open"),
                  Input("reset-pnl", "n_clicks"), Input("reset-pnl-cancel", "n_clicks"),
                  Input("reset-pnl-confirm", "n_clicks"), prevent_initial_call=True)
    def toggle_reset_pnl(*_):
        return ctx.triggered_id == "reset-pnl"

    @app.callback(Output("message", "children"),
                  Input("start-confirm", "n_clicks"), Input("stop", "n_clicks"), Input("flatten-confirm", "n_clicks"),
                  Input("reset-pnl-confirm", "n_clicks"), prevent_initial_call=True)
    def act(*_):
        if not ctx.triggered or not ctx.triggered[0]["value"]:
            return no_update
        action = {"start-confirm": control.start, "stop": control.stop, "flatten-confirm": control.flatten,
                  "reset-pnl-confirm": lambda: pnl.reset(project.live_records, now())}
        result = action[ctx.triggered_id]()
        return dbc.Alert(f"> {result}", duration=MESSAGE_MS, className="message-line")

    # ----- Backtest vs live -----

    @app.callback(Output("compare-day", "options"), Output("compare-day", "value"),
                  Input("tabs", "active_tab"), State("compare-day", "value"))
    def compare_days(active, chosen):
        if active != COMPARE:
            return no_update, no_update
        days = comparison.traded_days(project.live_records)
        return [{"label": day, "value": day} for day in days], chosen if chosen in days else (days[0] if days else None)

    @app.callback(Output("compare-body", "children"), Output("backtest-poll", "disabled"),
                  Input("compare-day", "value"), Input("backtest-poll", "n_intervals"),
                  Input("run-backtest", "n_clicks"), State("tabs", "active_tab"))
    def refresh_compare(day, _, __, active):
        """Redrawn when the day changes or its backtest starts, then every couple of seconds while it runs."""
        if ctx.triggered_id == "run-backtest" and day:
            control.run_backtest(day, comparison.live_start(project.live_records, day))
        job = control.jobs.get(day) if day else None
        backtesting = bool(job and job.state == "running")
        if active != COMPARE:
            return no_update, not backtesting
        if not day:
            return html.Div("NO TRADED DAYS RECORDED YET", className="empty"), True
        result = comparison.compare(project.live_records, project.backtest_records(day), day)
        notes = []
        if job and job.state == "running":
            notes.append(html.Div(f"> Backtesting {day} {job.start.describe()}...", className="warning-line"))
        elif job and job.state == "failed":
            notes.append(panel(0, "Backtest failed", html.Pre(job.output[-2000:], className="log")))
        if not result["has_backtest"]:
            notes.append(html.Div("NO BACKTEST OF THIS DAY YET: PRESS RUN BACKTEST", className="empty"))
            return html.Div(notes), not backtesting
        return html.Div(notes + [
            side_by_side(panel(1, "P&L since the open: live vs backtest", chart(views.comparison_figure(result))),
                         panel(2, "Summary", table(views.comparison_table(result)))),
            panel(3, "Fills, side by side", table(views.fills_table(result))),
        ]), not backtesting

    # ----- History -----

    @app.callback(Output("history-stats", "children"), Output("history-daily", "figure"),
                  Output("history-days", "children"), Output("history-day-equity", "figure"),
                  Output("history-day", "options"), Output("history-day", "value"), Output("history-sent", "data"),
                  Input("tabs", "active_tab"), Input("slow", "n_intervals"), Input("history-day", "value"),
                  State("history-sent", "data"))
    def refresh_history(active, _, chosen_day, sent_before):
        if active != HISTORY:
            return (*[no_update] * 6, sent_before)
        sent = SentParts(sent_before)
        trades, equity = records.trades(project.live_records), records.equity(project.live_records)
        history = metrics.day_history(trades, equity, pnl.daily(project.live_records))
        days = list(history["day"])
        day = chosen_day if chosen_day in days else (days[0] if days else None)
        intraday = equity[equity["day"] == day] if day else equity.iloc[0:0]
        return (sent.update("stats", views.history_kpis(history),
                            lambda kpis: segments([kpi_segment(k) for k in kpis])),
                sent.update("daily", history.values.tolist(), lambda _: views.daily_pnl_figure(history)),
                sent.update("days", views.history_table(history), table),
                sent.update("day", (day, intraday.values.tolist()),
                            lambda _: views.equity_figure([("Equity", intraday, views.LIVE_COLOUR)], day or "")),
                sent.update("options", days, lambda names: [{"label": d, "value": d} for d in names]),
                day if day != chosen_day else no_update,
                sent.fingerprints)

    # ----- Strategies -----

    @app.callback(Output("strategies-pnl", "figure"), Output("strategies-by-stock", "children"),
                  Output("strategies-table", "children"), Output("strategies-sent", "data"),
                  Input("tabs", "active_tab"), Input("slow", "n_intervals"), State("strategies-sent", "data"))
    def refresh_strategies(active, _, sent_before):
        if active != STRATEGIES:
            return no_update, no_update, no_update, sent_before
        sent = SentParts(sent_before)
        trades = records.trades(project.live_records)
        closed = metrics.closed_trades(trades)
        return (sent.update("pnl", closed.values.tolist(), lambda _: views.strategy_pnl_figure(closed)),
                sent.update("by-stock", views.strategy_stock_table(metrics.strategy_by_stock(trades)), table),
                sent.update("table", views.strategies_table(metrics.strategy_performance(trades)), table),
                sent.fingerprints)

    # ----- Research -----

    @app.callback(Output("research-holdout-modal", "is_open"),
                  Input("research-holdout", "n_clicks"), Input("research-holdout-cancel", "n_clicks"),
                  Input("research-holdout-confirm", "n_clicks"), prevent_initial_call=True)
    def ask_before_the_holdout(_, __, ___):
        return ctx.triggered_id == "research-holdout"

    @app.callback(Output("research-clear-modal", "is_open"),
                  Input("research-clear", "n_clicks"), Input("research-clear-cancel", "n_clicks"),
                  Input("research-clear-confirm", "n_clicks"), prevent_initial_call=True)
    def ask_before_clearing(_, __, ___):
        return ctx.triggered_id == "research-clear"

    @app.callback(Output("research-status", "children"), Output("research-bar", "style"),
                  Output("run-research", "disabled"), Output("research-holdout", "disabled"),
                  Output("research-clear", "disabled"),
                  Input("fast", "n_intervals"), Input("run-research", "n_clicks"),
                  Input("research-holdout-confirm", "n_clicks"), Input("research-clear-confirm", "n_clicks"),
                  Input("research-study", "value"), State("tabs", "active_tab"))
    def research_progress(_, __, ___, ____, key, active):
        """The chosen study's progress bar and time left, every couple of seconds while the tab is open."""
        study = research.study_of(key)
        control = studies[study.key]
        pressed = bool(ctx.triggered and ctx.triggered[0]["value"])
        done = ""
        if ctx.triggered_id == "run-research" and pressed:
            done = control.run() + ". "
        elif ctx.triggered_id == "research-holdout-confirm" and pressed:
            done = control.run(holdout=True) + ". "
        elif ctx.triggered_id == "research-clear-confirm" and pressed:
            done = research.clear_results(project, studies) + ". "
        elif active != RESEARCH:
            return no_update, no_update, no_update, no_update, no_update
        text, fraction = views.research_status(control.progress(), research.load_report(project, study),
                                               time.time(), study)
        busy = control.running()
        anything_busy = any(other.running() for other in studies.values())
        return done + text, {"width": f"{fraction * 100:.1f}%"}, busy, busy, anything_busy

    @app.callback(Output("research-variant", "options"), Output("research-variant", "value"),
                  Input("tabs", "active_tab"), Input("slow", "n_intervals"), Input("research-study", "value"),
                  State("research-variant", "value"))
    def research_variant_choices(active, _, key, chosen):
        if active != RESEARCH:
            return no_update, no_update
        variants = views.research_variants(research.load_report(project, research.study_of(key)))
        return ([{"label": name.upper(), "value": name} for name in variants],
                chosen if chosen in variants else (variants[0] if variants else None))

    @app.callback(Output("research-stats", "children"), Output("research-chart", "figure"),
                  Output("research-moves", "children"), Output("research-gates", "children"),
                  Output("research-results", "children"), Output("research-leaderboard", "children"),
                  Output("research-sent", "data"),
                  Input("tabs", "active_tab"), Input("slow", "n_intervals"), Input("research-variant", "value"),
                  Input("research-study", "value"), Input("research-clear-confirm", "n_clicks"),
                  State("research-sent", "data"))
    def refresh_research(active, _, variant, key, __, sent_before):
        if active != RESEARCH:
            return (*[no_update] * 6, sent_before)
        report_json = research.load_report(project, research.study_of(key))
        sent = SentParts(sent_before)
        generated = (key, report_json.get("generated_utc")) if report_json else None
        if not report_json:
            empty = html.Div("NO RESULTS YET: RUN RESEARCH", className="empty")
            return ("", views.research_figure(None, None), empty, empty, empty, empty, SentParts(None).fingerprints)
        return (sent.update("stats", generated, lambda _: segments([kpi_segment(kpi)
                                                                    for kpi in views.research_kpis(report_json)])),
                sent.update("chart", (generated, variant), lambda _: views.research_figure(report_json, variant)),
                sent.update("moves", generated, lambda _: table(views.moves_table(report_json))),
                sent.update("gates", generated, lambda _: table(views.gates_table(report_json))),
                sent.update("results", generated, lambda _: table(views.research_results_table(report_json))),
                sent.update("leaderboard", generated, lambda _: leaderboard(report_json)),
                sent.fingerprints)

    # ----- Picks -----

    @app.callback(Output("screen-status", "children"), Output("screen-bar", "style"), Output("run-screen", "disabled"),
                  Input("fast", "n_intervals"), Input("run-screen", "n_clicks"), State("tabs", "active_tab"),
                  State("screen-strategy", "value"))
    def screen_progress(_, __, active, strategy):
        """The screen's progress bar and time left, every couple of seconds while the tab is open."""
        started = ""
        if ctx.triggered_id == "run-screen":
            started = screen.run([strategy] if strategy and strategy != ALL_STRATEGIES else None) + ". "
        elif active != PICKS:
            return no_update, no_update, no_update
        text, fraction = views.screen_status(screen.progress(), picks.saved_runs(project), time.time())
        return started + text, {"width": f"{fraction * 100:.1f}%"}, screen.running()

    @app.callback(Output("screen-strategy", "options"), Output("screen-strategy", "value"),
                  Input("tabs", "active_tab"), State("screen-strategy", "value"))
    def screen_strategy_choices(active, chosen):
        """Screen every strategy, or just one (from config/screen.json)."""
        if active != PICKS:
            return no_update, no_update
        choices = [ALL_STRATEGIES, *picks.screen_strategies(project)]
        return [{"label": choice, "value": choice} for choice in choices], chosen or ALL_STRATEGIES

    @app.callback(Output("picks-run-select", "options"), Output("picks-run-select", "value"),
                  Output("picks-run-named", "children"),
                  Input("tabs", "active_tab"), Input("slow", "n_intervals"), Input("picks-run-search", "value"),
                  Input("picks-run-name-save", "n_clicks"), State("picks-run-select", "value"),
                  State("picks-run-name", "value"))
    def picks_run_choices(active, _, search, __, chosen, name):
        """Every saved run as "date #id  name", those matching the search; SAVE NAME names the one showing."""
        if active != PICKS:
            return no_update, no_update, no_update
        named = ""
        if ctx.triggered_id == "picks-run-name-save" and chosen:
            named = picks.name_run(project, chosen, name or "")
        runs = picks.matching_runs(project, search)
        options = [{"label": picks.run_label(project, run), "value": run} for run in runs]
        return options, chosen if chosen in runs else (runs[0] if runs else None), named

    @app.callback(Output("picks-run-name", "value"), Input("picks-run-select", "value"))
    def picks_run_name(run):
        """The name field shows the chosen run's name, ready to change."""
        return picks.run_name(project, run) if run else ""

    @app.callback(Output("auto-trade", "value"), Output("auto-trade-last", "children"),
                  Input("tabs", "active_tab"), Input("slow", "n_intervals"), Input("auto-trade", "value"))
    def auto_trade(active, _, ticked):
        """The tick box: trade the weekend screen's picks and restart the trader once they're saved."""
        if ctx.triggered_id == "auto-trade":
            picks.set_auto_trade(project, bool(ticked))
        elif active != PICKS:
            return no_update, no_update
        return picks.auto_trade_on(project), picks.last_auto_trade(project)

    @app.callback(Output("picks-stats", "children"), Output("picks-pnl", "figure"), Output("picks-table", "children"),
                  Output("picks-run", "children"), Output("current-picks", "children"),
                  Output("picks-days", "children"), Output("picks-sent", "data"),
                  Input("tabs", "active_tab"), Input("slow", "n_intervals"), Input("portfolio-loaded", "data"),
                  Input("picks-run-select", "value"), State("picks-sent", "data"))
    def refresh_picks(active, _, __, selected, sent_before):
        if active != PICKS:
            return (*[no_update] * 6, sent_before)
        sent = SentParts(sent_before)
        days = picks.comparison(project, comparison.traded_days(project.live_records))
        runs = picks.saved_runs(project)
        latest = selected if selected in runs else (runs[0] if runs else None)
        chosen = picks.picks_table(project, latest) if latest else pd.DataFrame()
        loaded = (picks.loaded_run(project), picks.next_portfolio(project), picks.portfolio_list(project))
        return (sent.update("stats", views.picks_kpis(days), lambda kpis: segments([kpi_segment(k) for k in kpis])),
                sent.update("pnl", days.values.tolist(), lambda _: views.picks_figure(days)),
                sent.update("table", views.weekly_picks_table(chosen), table),
                sent.update("run", (latest, loaded[0], picks.screened_with(project, latest) if latest else []),
                            lambda _: picks_heading(project, latest, loaded[0]) if latest else ""),
                sent.update("current", loaded, lambda _: current_picks(project)),
                sent.update("days", views.picks_days_table(days), table),
                sent.fingerprints)

    @app.callback(Output("trade-picks-modal", "is_open"), Output("trade-picks-body", "children"),
                  Output("trade-picks-choice", "data"), Output("portfolio-status", "children"),
                  Output("trade-config", "disabled"), Output("portfolio-loaded", "data"),
                  Input({"type": TRADE_PICKS, "run": ALL}, "n_clicks"), Input("trade-picks-cancel", "n_clicks"),
                  Input("trade-picks-confirm", "n_clicks"), Input(f"trade-picks-{RESTART_LATER}", "n_clicks"),
                  Input("trade-config", "n_clicks"), Input("tabs", "active_tab"), Input("slow", "n_intervals"),
                  State("trade-picks-choice", "data"))
    def choose_portfolio(_, __, ___, ____, _____, active, ______, choice):
        """TRADE THESE asks whether to restart the trader to trade them now, or let it switch once it's closed
        and flat; BACK TO CONFIG undoes it."""
        clicked = ctx.triggered_id
        pressed = bool(ctx.triggered and ctx.triggered[0]["value"])   # not just buttons appearing on the page
        is_open, body, done = no_update, no_update, ""
        if isinstance(clicked, dict) and pressed:
            run = clicked["run"]
            return True, trade_picks_question(run), run, no_update, no_update, no_update
        if clicked in ("trade-picks-confirm", f"trade-picks-{RESTART_LATER}") and pressed and choice:
            done = picks.trade_picks(project, choice) + ". "
            if clicked == "trade-picks-confirm" and picks.loaded_run(project) == choice:   # saved: trade them now
                done += control.restart() + ". "
            is_open = False
        elif clicked == "trade-picks-cancel" and pressed:
            is_open = False
        elif clicked == "trade-config" and pressed:
            done = picks.trade_config(project) + ". "
        elif active != PICKS:
            return no_update, no_update, no_update, no_update, no_update, no_update
        running = None
        if control.running_pid():   # a trader built before it reported this traded config/strategy.json
            running = records.status(project.live_records).get("run", {}).get("portfolio", picks.CONFIG_PORTFOLIO)
        upcoming = picks.next_portfolio(project)
        return (is_open, body, no_update, done + views.portfolio_status(running, upcoming),
                upcoming == picks.CONFIG_PORTFOLIO, upcoming if done else no_update)   # only on a change

    def trade_picks_question(run: str) -> str:
        """What TRADE THESE asks: the picks, and what restarting now would leave behind."""
        portfolio = picks.picks_portfolio(project, run) or []
        question = f"Trade the picks from {picks.run_label(project, run)} ({picks.describe_portfolio(portfolio)})? "
        if not control.running_pid():
            return question + ("The trader is stopped: TRADE THEM AND RESTART NOW starts it with them, TRADE "
                               "THEM leaves them for its next Start.")
        question += ("TRADE THEM AND RESTART NOW stops the trader and starts it again with them; TRADE THEM lets it "
                     "switch by itself once the market's closed and it holds nothing.")
        left = picks.held_outside(project, portfolio)
        if left:
            question += (f" It holds {', '.join(left)}, which these picks don't trade: a restarted trader wouldn't "
                         f"manage or close them, so FLATTEN first, or let it switch after the close.")
        return question

    # ----- Report -----

    @app.callback(Output("report-source", "options"), Output("report-source", "value"),
                  Input("tabs", "active_tab"), State("report-source", "value"))
    def report_sources(active, chosen):
        if active != REPORT:
            return no_update, no_update
        sources = report.sources(project)
        values = [value for value, _ in sources]
        return ([{"label": label, "value": value} for value, label in sources],
                chosen if chosen in values else report.LIVE_SOURCE)

    @app.callback(Output("report-stats", "children"),
                  *[Output(f"report-{chart}", "figure") for chart in REPORT_CHARTS], Output("report-sent", "data"),
                  Input("report-source", "value"), Input("tabs", "active_tab"), Input("slow", "n_intervals"),
                  State("report-sent", "data"))
    def refresh_report(source, active, _, sent_before):
        if active != REPORT or not source:
            return (*[no_update] * (1 + len(REPORT_CHARTS)), sent_before)
        sent = SentParts(sent_before)
        days = report.daily(records.equity(report.folder_of(project, source)))
        key = source   # each source keeps its own zoom
        figures = {"growth": lambda: views.growth_figure(days, key),
                   "drawdown": lambda: views.drawdown_figure(days, key),
                   "monthly": lambda: views.monthly_heatmap(report.monthly_returns(days), key),
                   "daily": lambda: views.daily_returns_figure(days, key),
                   "distribution": lambda: views.distribution_figure(days, key),
                   "qq": lambda: views.qq_figure(days, key),
                   "rolling": lambda: views.rolling_figure(report.rolling(days), days, key)}
        data = (source, days.values.tolist())
        return (sent.update("stats", views.report_kpis(report.summary(days)),
                            lambda kpis: segments([kpi_segment(k) for k in kpis])),
                *[sent.update(chart, data, lambda _, build=figures[chart]: build()) for chart in REPORT_CHARTS],
                sent.fingerprints)

    # ----- System: the portfolio, order latency, the data and the server, the trader's output -----

    @app.callback(Output("system-tab", "children"), Input("tabs", "active_tab"), Input("slow", "n_intervals"))
    def refresh_system(active, _):
        if active != SYSTEM:
            return no_update
        log = records.log_tail(project.live_records, LOG_LINES) or "No output yet"
        latency = metrics.latency_by_day(records.trades(project.live_records))
        sizes = server.folder_sizes(project.data_root)
        machine = views.server_table(server.disk(project.data_root), server.memory(), server.load(),
                                     server.uptime_seconds(), server.deployed(project), os.cpu_count() or 1)
        return html.Div([
            side_by_side(panel(1, f"Portfolio  {picks.next_portfolio(project)}", table(views.portfolio_table(project))),
                         panel(2, "Order latency by day (medians)", table(views.latency_table(latency)))),
            side_by_side(panel(3, "Data", table(views.data_table(sizes, server.data_limit_bytes(project)))),
                         panel(4, "Server", table(machine))),
            panel(5, "Trader log", html.Pre(log, className="log")),
        ])

    return app


def main() -> None:
    parser = argparse.ArgumentParser(description="AlgoTrader's web dashboard (this computer only)")
    parser.add_argument("--port", type=int, default=PORT)
    args = parser.parse_args()
    project = Project.find()
    logging.getLogger(REQUEST_LOGGER).setLevel(logging.ERROR)
    print(f"Dashboard for {project.root} on http://{HOST}:{args.port}")
    create_app(project, end_of_day_backtests=True).run(host=HOST, port=args.port, debug=False)
