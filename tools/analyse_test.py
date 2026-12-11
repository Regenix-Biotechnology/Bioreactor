#!/usr/bin/env python3
"""
Analysis of a REGENIX bioreactor test from the JSON export of the front-end
(page Data -> Export JSON: {"readings": [...], "serialPrints": [{"line", "timestamp"}, ...]}).

Three analyses:

  conditions   one line per condition of a TEST_COND sequence (Phase 2 / Phase 3):
               chamber CO2 / O2 and enclosure CO2 against their setpoints, pH, DO, temperature,
               valve pulses. The first hours of each condition (--settle-h) are left out.
  window       the same statistics on one time window (--from / --to), e.g. the CO2 / O2
               recentring check, with a PASS / FAIL verdict.
  phco2        pH -> CO2 regulation: every EVENT:PH_CO2 decision, check of the correction
               against the firmware rule, time for the pH to come back into its zone.

Examples:
  python analyse_test.py conditions TestPhase3.json --out phase3
  python analyse_test.py window Recentring.json --from "2026-12-11 20:00" --to "2026-12-12 08:00"
  python analyse_test.py phco2 TestPhCO2.json --out phco2

Outputs (folder --out, default "analysis"): summary CSV, PNG figure, and a text summary printed
in the terminal. Python 3.9+; matplotlib is optional (no figure without it).
"""
import argparse
import csv
import json
import math
import os
import statistics
import sys
from datetime import datetime, timedelta

try:
    from zoneinfo import ZoneInfo
except ImportError:  # Python < 3.9
    ZoneInfo = None

# Acceptance limits of the recentring check (window mode)
RECENTRING_CO2_MEAN_ERROR_PPM = 3000.0
RECENTRING_O2_MEAN_ERROR_PCT = 1.0
# pH -> CO2 rule of the firmware (ph_co2_regulation.cpp)
PH_TARGET_MARGIN = 0.05
CO2_TRIM_MAX_STEP_PPM = 10000.0
CO2_TRIM_LIMIT_PPM = 60000.0
CO2_SP_MIN_PPM = 40000.0
CO2_SP_MAX_PPM = 220000.0
# Bands used for the "time in band" columns when the firmware does not send a tolerance
DEFAULT_CO2_TOL_PPM = 15000.0
DEFAULT_O2_TOL_PCT = 5.0
AIR_CO2_TOL_PCT = 0.5


# ------------------------------------------------------------------------------------ reading

def parse_fields(line):
    """'ENV;A=1;B=x' -> {'A': '1', 'B': 'x'} (segments without '=' are ignored)."""
    fields = {}
    for segment in line.split(';')[1:]:
        if '=' in segment:
            key, value = segment.split('=', 1)
            fields[key.strip().upper()] = value.strip()
    return fields


def number(fields, key):
    try:
        value = float(fields[key])
    except (KeyError, ValueError):
        return None
    return value if math.isfinite(value) else None


def valid(fields, key):
    return fields.get(key) == '1'


class Export:
    """Time series and events read from the serial lines of the export."""

    def __init__(self, path):
        with open(path, encoding='utf-8') as f:
            data = json.load(f)
        prints = sorted(data.get('serialPrints', []), key=lambda p: p['timestamp'])
        if not prints:
            sys.exit('No serialPrints in the export: export as JSON from the Data page.')
        self.env = []       # dicts: t (ms) + values
        self.sensors = []   # dicts: t, ph, do
        self.events = []    # (t, line)
        self.valves = []    # (t, fields) of CHAMBER_VALVES lines
        for p in prints:
            line, t = p['line'], p['timestamp']
            if line.startswith('ENV;'):
                self._add_env(t, parse_fields(line))
            elif line.startswith('SENSORS;'):
                f = parse_fields(line)
                self.sensors.append({
                    't': t,
                    'ph': number(f, 'PH') if valid(f, 'PH_VALID') else None,
                    'do': number(f, 'DO') if valid(f, 'DO_VALID') else None,
                })
            elif line.startswith('CHAMBER_VALVES;'):
                self.valves.append((t, parse_fields(line)))
            elif line.startswith(('EVENT:', 'ERR:', 'OK:', 'APP:', 'Hello')):
                self.events.append((t, line))
        self.t_first = prints[0]['timestamp']
        self.t_last = prints[-1]['timestamp']

    def _add_env(self, t, f):
        air = number(f, 'BIO_AIR_CO2_PCT')
        air_valid = f.get('BIO_AIR_CO2_VALID', '1') == '1' and air is not None and air >= 0
        self.env.append({
            't': t,
            'state': number(f, 'STATE'),
            'step': number(f, 'TEST_COND_STEP'),
            'co2': number(f, 'CH_CO2_PPM') if valid(f, 'CH_CO2_VALID') else None,
            'co2_sp': number(f, 'CH_CO2_SP_PPM'),
            'co2_base': number(f, 'CH_CO2_BASE_SP_PPM'),
            'co2_trim': number(f, 'CO2_PH_TRIM_PPM'),
            'co2_tol': number(f, 'CH_CO2_TOL_PPM'),
            'o2': number(f, 'CH_O2_PCT') if valid(f, 'CH_O2_VALID') else None,
            'o2_sp': number(f, 'CH_O2_SP_PCT'),
            'o2_tol': number(f, 'CH_O2_TOL_PCT'),
            'air_co2': air if air_valid else None,
            'air_co2_sp': number(f, 'BIO_AIR_CO2_SP_PCT'),
            'air_open_s': number(f, 'BIO_AIR_CO2_OPEN_S'),
            'water_t': number(f, 'WATER_T_C') if valid(f, 'WATER_T_VALID') else None,
            'water_sp': number(f, 'WATER_T_SP_C'),
            'ph_min': number(f, 'PH_MIN'),
            'ph_max': number(f, 'PH_MAX'),
            'door': f.get('DOOR_OPEN') == '1',
        })

    def env_between(self, t0, t1):
        return [r for r in self.env if t0 <= r['t'] < t1]

    def sensors_between(self, t0, t1):
        return [r for r in self.sensors if t0 <= r['t'] < t1]

    def env_before(self, t):
        """Last ENV row strictly before t (None if none)."""
        lo, hi = 0, len(self.env)
        while lo < hi:
            mid = (lo + hi) // 2
            if self.env[mid]['t'] < t:
                lo = mid + 1
            else:
                hi = mid
        return self.env[lo - 1] if lo else None


# ------------------------------------------------------------------------------------ statistics

def describe(values):
    values = [v for v in values if v is not None]
    if not values:
        return None
    ordered = sorted(values)
    pick = lambda q: ordered[min(len(ordered) - 1, int(q * len(ordered)))]
    return {
        'n': len(values),
        'mean': statistics.fmean(values),
        'median': statistics.median(values),
        'sd': statistics.pstdev(values) if len(values) > 1 else 0.0,
        'p05': pick(0.05),
        'p95': pick(0.95),
    }


def in_band(pairs, tolerance):
    """Share (%) of the (value, setpoint) pairs within ± tolerance."""
    pairs = [(v, sp) for v, sp in pairs if v is not None and sp is not None]
    if not pairs:
        return None
    return 100.0 * sum(abs(v - sp) <= tolerance for v, sp in pairs) / len(pairs)


def window_stats(export, t0, t1):
    rows = export.env_between(t0, t1)
    sens = export.sensors_between(t0, t1)
    s = {'start': t0, 'end': t1, 'hours': (t1 - t0) / 3.6e6, 'env_rows': len(rows)}
    if not rows:
        return s

    def setpoint(key):
        values = [r[key] for r in rows if r[key] is not None]
        return statistics.median(values) if values else None

    # Chamber CO2 / O2: error against the effective setpoint of each row
    co2_err = [r['co2'] - r['co2_sp'] for r in rows if r['co2'] is not None and r['co2_sp'] is not None]
    o2_err = [r['o2'] - r['o2_sp'] for r in rows if r['o2'] is not None and r['o2_sp'] is not None]
    co2_tol = setpoint('co2_tol') or DEFAULT_CO2_TOL_PPM
    o2_tol = setpoint('o2_tol') or DEFAULT_O2_TOL_PCT
    s['co2_sp'] = setpoint('co2_sp')
    s['co2_err'] = describe(co2_err)
    s['co2_in_tol_pct'] = in_band([(r['co2'], r['co2_sp']) for r in rows], co2_tol)
    s['co2_in_5k_pct'] = in_band([(r['co2'], r['co2_sp']) for r in rows], 5000)
    s['co2_tol'] = co2_tol
    s['o2_sp'] = setpoint('o2_sp')
    s['o2_err'] = describe(o2_err)
    s['o2_in_tol_pct'] = in_band([(r['o2'], r['o2_sp']) for r in rows], o2_tol)
    s['o2_in_2_pct'] = in_band([(r['o2'], r['o2_sp']) for r in rows], 2.0)
    s['o2_tol'] = o2_tol

    # Enclosure CO2
    s['air_sp'] = setpoint('air_co2_sp')
    s['air'] = describe([r['air_co2'] for r in rows])
    s['air_in_band_pct'] = in_band([(r['air_co2'], r['air_co2_sp']) for r in rows], AIR_CO2_TOL_PCT)
    s['air_invalid_pct'] = 100.0 * sum(r['air_co2'] is None for r in rows) / len(rows)
    opens = [r['air_open_s'] for r in rows if r['air_open_s'] is not None]
    # the counter restarts at 0 after a reboot: add the positive increments only
    s['air_valve_open_s'] = sum(max(0.0, b - a) for a, b in zip(opens, opens[1:])) if len(opens) > 1 else None

    # Medium
    s['ph'] = describe([r['ph'] for r in sens])
    s['do'] = describe([r['do'] for r in sens])
    s['water_t'] = describe([r['water_t'] for r in rows])
    s['water_sp'] = setpoint('water_sp')
    s['door_open_pct'] = 100.0 * sum(r['door'] for r in rows) / len(rows)

    # Chamber valve decisions (one CHAMBER_VALVES line per decision, every 60 s)
    count = {'CO2': 0, 'O2': 0, 'AIR': 0}
    total_ms = {'CO2': 0.0, 'O2': 0.0, 'AIR': 0.0}
    for t, f in export.valves:
        if t0 <= t < t1:
            for gas in count:
                if f.get(gas) == 'OPEN':
                    count[gas] += 1
                    total_ms[gas] += number(f, gas + '_MS') or 0.0
    s['pulses'] = count
    s['pulse_ms'] = total_ms
    return s


# ------------------------------------------------------------------------------------ formatting

class Clock:
    def __init__(self, tz):
        self.tz = ZoneInfo(tz) if (ZoneInfo and tz) else None

    def fmt(self, t_ms):
        d = datetime.fromtimestamp(t_ms / 1000.0, self.tz) if self.tz else datetime.fromtimestamp(t_ms / 1000.0)
        return d.strftime('%Y-%m-%d %H:%M')

    def parse(self, text):
        d = datetime.fromisoformat(text)
        if d.tzinfo is None and self.tz:
            d = d.replace(tzinfo=self.tz)
        return int(d.timestamp() * 1000)


def g(d, key, fmt='{:.0f}'):
    if d is None or d.get(key) is None:
        return ''
    return fmt.format(d[key])


def summary_row(clock, label, s):
    return {
        'window': label,
        'start': clock.fmt(s['start']),
        'end': clock.fmt(s['end']),
        'hours': f"{s['hours']:.1f}",
        'co2_sp_ppm': g(s, 'co2_sp'),
        'co2_err_mean_ppm': g(s.get('co2_err'), 'mean'),
        'co2_err_median_ppm': g(s.get('co2_err'), 'median'),
        'co2_err_sd_ppm': g(s.get('co2_err'), 'sd'),
        'co2_in_tol_pct': g(s, 'co2_in_tol_pct', '{:.1f}'),
        'co2_in_5000_pct': g(s, 'co2_in_5k_pct', '{:.1f}'),
        'o2_sp_pct': g(s, 'o2_sp', '{:.1f}'),
        'o2_err_mean_pct': g(s.get('o2_err'), 'mean', '{:.2f}'),
        'o2_err_median_pct': g(s.get('o2_err'), 'median', '{:.2f}'),
        'o2_err_sd_pct': g(s.get('o2_err'), 'sd', '{:.2f}'),
        'o2_in_tol_pct': g(s, 'o2_in_tol_pct', '{:.1f}'),
        'o2_in_2pt_pct': g(s, 'o2_in_2_pct', '{:.1f}'),
        'air_co2_sp_pct': g(s, 'air_sp', '{:.2f}'),
        'air_co2_mean_pct': g(s.get('air'), 'mean', '{:.2f}'),
        'air_co2_sd_pct': g(s.get('air'), 'sd', '{:.2f}'),
        'air_co2_in_0.5_pct': g(s, 'air_in_band_pct', '{:.1f}'),
        'air_co2_invalid_pct': g(s, 'air_invalid_pct', '{:.1f}'),
        'air_valve_open_s': g(s, 'air_valve_open_s', '{:.0f}'),
        'ph_mean': g(s.get('ph'), 'mean', '{:.3f}'),
        'ph_sd': g(s.get('ph'), 'sd', '{:.3f}'),
        'do_mean_pct': g(s.get('do'), 'mean', '{:.1f}'),
        'water_t_mean_c': g(s.get('water_t'), 'mean', '{:.2f}'),
        'door_open_pct': g(s, 'door_open_pct', '{:.1f}'),
        'co2_pulses': s.get('pulses', {}).get('CO2', ''),
        'o2_pulses': s.get('pulses', {}).get('O2', ''),
        'air_purges': s.get('pulses', {}).get('AIR', ''),
    }


def write_csv(path, rows):
    if not rows:
        return
    with open(path, 'w', newline='', encoding='utf-8') as f:
        writer = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        writer.writeheader()
        writer.writerows(rows)


def print_table(rows, columns):
    widths = [max(len(c), *(len(str(r.get(c, ''))) for r in rows)) for c in columns]
    print('  '.join(c.ljust(w) for c, w in zip(columns, widths)))
    for r in rows:
        print('  '.join(str(r.get(c, '')).ljust(w) for c, w in zip(columns, widths)))


# ------------------------------------------------------------------------------------ figure

def plot(export, clock, t0, t1, path, spans=(), events=()):
    try:
        import matplotlib
        matplotlib.use('Agg')
        import matplotlib.pyplot as plt
        import matplotlib.dates as mdates
    except ImportError:
        print('matplotlib not installed: no figure.')
        return
    rows = export.env_between(t0, t1)
    sens = export.sensors_between(t0, t1)
    if not rows:
        return
    tz = clock.tz
    when = lambda t: datetime.fromtimestamp(t / 1000.0, tz)
    fig, axes = plt.subplots(4, 1, figsize=(13, 11), sharex=True)
    ink, sp_ink = '#1f4e79', '#c0504d'

    def series(ax, key, sp_key, label, unit, scale=1.0):
        pts = [(when(r['t']), r[key] / scale) for r in rows if r[key] is not None]
        sps = [(when(r['t']), r[sp_key] / scale) for r in rows if r[sp_key] is not None]
        if pts:
            ax.plot(*zip(*pts), lw=0.6, color=ink, label=label)
        if sps:
            ax.plot(*zip(*sps), lw=1.6, color=sp_ink, drawstyle='steps-post', label='setpoint')
        ax.set_ylabel(unit)
        ax.legend(loc='upper left', fontsize=8, frameon=False)
        ax.grid(alpha=0.25)

    series(axes[0], 'co2', 'co2_sp', 'Chamber CO2', 'CO2 (×1000 ppm)', 1000.0)
    series(axes[1], 'o2', 'o2_sp', 'Chamber O2', 'O2 (%)')
    series(axes[2], 'air_co2', 'air_co2_sp', 'Enclosure CO2', 'Enclosure CO2 (%)')
    ph = [(when(r['t']), r['ph']) for r in sens if r['ph'] is not None]
    if ph:
        axes[3].plot(*zip(*ph), lw=0.6, color=ink, label='pH')
    band = [r for r in rows if r['ph_min'] is not None and r['ph_max'] is not None]
    if band:
        axes[3].fill_between([when(r['t']) for r in band], [r['ph_min'] for r in band], [r['ph_max'] for r in band],
                             color='#9bbb59', alpha=0.25, step='post', label='pH zone')
    axes[3].set_ylabel('pH')
    axes[3].legend(loc='upper left', fontsize=8, frameon=False)
    axes[3].grid(alpha=0.25)
    for i, (a, b, label) in enumerate(spans):
        for ax in axes:
            ax.axvspan(when(a), when(b), color='#000000', alpha=0.04 if i % 2 else 0.0)
        axes[0].text(when(a), 1.01, label, transform=axes[0].get_xaxis_transform(), fontsize=8)
    for t, label, colour in events:
        for ax in axes:
            ax.axvline(when(t), color=colour, lw=0.8, alpha=0.7)
        axes[3].text(when(t), 0.02, label, transform=axes[3].get_xaxis_transform(), fontsize=7, rotation=90, color=colour)
    axes[-1].xaxis.set_major_formatter(mdates.DateFormatter('%d/%m %Hh', tz=tz))
    fig.tight_layout()
    fig.savefig(path, dpi=130)
    plt.close(fig)
    print(f'Figure: {path}')


# ------------------------------------------------------------------------------------ analyses

def find_conditions(export):
    """[(t_start, t_end, step, fields)] from the EVENT:TEST_COND events (STEP_START / RESUMED)."""
    starts = []
    for t, line in export.events:
        if line.startswith(('EVENT:TEST_COND:STEP_START', 'EVENT:TEST_COND:RESUMED')):
            f = parse_fields(line)
            if line.startswith('EVENT:TEST_COND:RESUMED'):
                # resumed after a reboot: the step started ELAPSED_S earlier
                t = t - int((number(f, 'ELAPSED_S') or 0) * 1000)
                starts = [s for s in starts if s[2] != int(number(f, 'STEP'))]
            starts.append((t, f, int(number(f, 'STEP'))))
    ends = [(t, line) for t, line in export.events
            if line.startswith(('EVENT:TEST_COND:STEP_END', 'EVENT:TEST_COND:STOPPED', 'EVENT:TEST_COND:SEQUENCE_COMPLETE'))]
    result = []
    for i, (t, f, step) in enumerate(starts):
        nxt = starts[i + 1][0] if i + 1 < len(starts) else export.t_last
        end = next((te for te, _ in ends if t < te <= nxt), nxt)
        result.append((t, end, step, f))
    return result


def run_conditions(args, export, clock):
    conds = find_conditions(export)
    if not conds:
        sys.exit('No EVENT:TEST_COND:STEP_START in the export.')
    settle = int(args.settle_h * 3.6e6)
    rows = []
    for t0, t1, step, f in conds:
        s = window_stats(export, min(t0 + settle, t1), t1)
        row = summary_row(clock, f'C{step}', s)
        row = {'condition': step, 'plan': f.get('PLAN', ''), 'o2_cond': f.get('O2', ''), 'co2_cond': f.get('CO2', ''),
               'air_co2_cond': f.get('AIR_CO2', ''), 'condition_start': clock.fmt(t0), **row}
        rows.append(row)
    os.makedirs(args.out, exist_ok=True)
    write_csv(os.path.join(args.out, 'conditions_summary.csv'), rows)
    print(f'{len(rows)} conditions (first {args.settle_h:g} h of each left out)\n')
    print_table(rows, ['condition', 'co2_cond', 'air_co2_cond', 'hours', 'co2_err_mean_ppm', 'co2_err_sd_ppm',
                       'co2_in_tol_pct', 'o2_err_mean_pct', 'o2_in_tol_pct', 'air_co2_mean_pct',
                       'air_co2_in_0.5_pct', 'air_valve_open_s', 'ph_mean', 'do_mean_pct'])
    print(f"\nCSV: {os.path.join(args.out, 'conditions_summary.csv')}")
    faults = [(t, l) for t, l in export.events if l.startswith(('EVENT:AIR_CO2:FAULT', 'EVENT:ALARM:ON', 'Hello'))]
    if faults:
        print('\nEvents to look at:')
        for t, l in faults:
            print(f'  {clock.fmt(t)}  {l}')
    spans = [(t0, t1, f'C{step}') for t0, t1, step, _ in conds]
    plot(export, clock, conds[0][0], conds[-1][1], os.path.join(args.out, 'conditions.png'), spans)


def run_window(args, export, clock):
    t0 = clock.parse(args.start) if args.start else export.t_first
    t1 = clock.parse(args.end) if args.end else export.t_last
    s = window_stats(export, t0, t1)
    row = summary_row(clock, 'window', s)
    os.makedirs(args.out, exist_ok=True)
    write_csv(os.path.join(args.out, 'window_summary.csv'), [row])
    print(f"Window {row['start']} -> {row['end']} ({row['hours']} h, {s['env_rows']} ENV lines)\n")
    for key in ['co2_sp_ppm', 'co2_err_mean_ppm', 'co2_err_median_ppm', 'co2_err_sd_ppm', 'co2_in_tol_pct',
                'co2_in_5000_pct', 'o2_sp_pct', 'o2_err_mean_pct', 'o2_err_median_pct', 'o2_err_sd_pct',
                'o2_in_tol_pct', 'o2_in_2pt_pct', 'co2_pulses', 'o2_pulses', 'air_purges', 'ph_mean', 'do_mean_pct',
                'water_t_mean_c', 'door_open_pct']:
        print(f'  {key:22s} {row[key]}')
    co2 = s.get('co2_err')
    o2 = s.get('o2_err')
    if co2 and o2:
        ok_co2 = abs(co2['mean']) <= RECENTRING_CO2_MEAN_ERROR_PPM
        ok_o2 = abs(o2['mean']) <= RECENTRING_O2_MEAN_ERROR_PCT
        print('\nRecentring check (mean error against the setpoint):')
        print(f"  CO2 {co2['mean']:+.0f} ppm (limit ± {RECENTRING_CO2_MEAN_ERROR_PPM:.0f})  -> {'PASS' if ok_co2 else 'FAIL'}")
        print(f"  O2  {o2['mean']:+.2f} pt  (limit ± {RECENTRING_O2_MEAN_ERROR_PCT:.1f})   -> {'PASS' if ok_o2 else 'FAIL'}")
        print('  Reference before the recentring (Phase 2_2): CO2 4 000 to 6 000 ppm below, O2 about 2 points below.')
    plot(export, clock, t0, t1, os.path.join(args.out, 'window.png'))


def expected_step(sp, mean_ph, ph_min, ph_max):
    too_high = mean_ph > ph_max
    target = ph_max - PH_TARGET_MARGIN if too_high else ph_min + PH_TARGET_MARGIN
    step = sp * (10 ** (mean_ph - target) - 1)
    return max(-CO2_TRIM_MAX_STEP_PPM, min(CO2_TRIM_MAX_STEP_PPM, step))


def run_phco2(args, export, clock):
    t0 = clock.parse(args.start) if args.start else export.t_first
    t1 = clock.parse(args.end) if args.end else export.t_last
    events = [(t, l) for t, l in export.events if l.startswith('EVENT:PH_CO2:') and t0 <= t < t1]
    rows = []
    previous_trim = None
    for t, line in events:
        kind = line.split(';')[0].split(':')[2]
        f = parse_fields(line)
        before = export.env_before(t)
        row = {'time': clock.fmt(t), 'event': kind, 'reason': f.get('REASON', ''), 'ph_mean': f.get('PH', ''),
               'base_ppm': f.get('CO2_BASE_PPM', ''), 'trim_ppm': f.get('CO2_TRIM_PPM', ''),
               'setpoint_ppm': f.get('CO2_SP_PPM', ''), 'expected_trim_ppm': '', 'check': ''}
        trim = number(f, 'CO2_TRIM_PPM')
        old_trim = before['co2_trim'] if before and before['co2_trim'] is not None else previous_trim
        if kind == 'ADJUST' and before and number(f, 'PH') is not None and old_trim is not None:
            ph_min = before['ph_min'] if before['ph_min'] is not None else 7.2
            ph_max = before['ph_max'] if before['ph_max'] is not None else 7.4
            sp_before = before['co2_sp']
            if sp_before is not None:
                expected = old_trim + expected_step(sp_before, number(f, 'PH'), ph_min, ph_max)
                expected = max(-CO2_TRIM_LIMIT_PPM, min(CO2_TRIM_LIMIT_PPM, expected))
                base = number(f, 'CO2_BASE_PPM')
                if base is not None:
                    expected = max(CO2_SP_MIN_PPM - base, min(CO2_SP_MAX_PPM - base, expected))
                row['expected_trim_ppm'] = f'{expected:.0f}'
                # the ENV line before the event can be up to 1 s old: allow a small difference
                row['check'] = 'OK' if trim is not None and abs(trim - expected) <= 500 else 'CHECK'
        if trim is not None:
            previous_trim = trim
        rows.append(row)

    os.makedirs(args.out, exist_ok=True)
    write_csv(os.path.join(args.out, 'phco2_events.csv'), rows)
    print(f'{len(rows)} EVENT:PH_CO2 between {clock.fmt(t0)} and {clock.fmt(t1)}\n')
    if rows:
        print_table(rows, ['time', 'event', 'reason', 'ph_mean', 'base_ppm', 'trim_ppm', 'setpoint_ppm',
                           'expected_trim_ppm', 'check'])

    # pH in its zone, hour by hour
    sens = export.sensors_between(t0, t1)
    env = export.env_between(t0, t1)
    hours = []
    h = t0
    while h < t1:
        part = [r['ph'] for r in sens if h <= r['t'] < h + 3600000 and r['ph'] is not None]
        e = export.env_before(h + 3600000)
        if part and e and e['ph_min'] is not None:
            mean = statistics.fmean(part)
            hours.append({'hour': clock.fmt(h), 'ph_mean': f'{mean:.3f}',
                          'in_zone': 'yes' if e['ph_min'] <= mean <= e['ph_max'] else 'no',
                          'co2_sp_ppm': f"{e['co2_sp']:.0f}" if e['co2_sp'] is not None else '',
                          'trim_ppm': f"{e['co2_trim']:.0f}" if e['co2_trim'] is not None else ''})
        h += 3600000
    write_csv(os.path.join(args.out, 'phco2_hourly.csv'), hours)
    if hours:
        print('\nHourly mean pH:')
        print_table(hours, ['hour', 'ph_mean', 'in_zone', 'co2_sp_ppm', 'trim_ppm'])
        first_adjust = next((r for r in rows if r['event'] == 'ADJUST'), None)
        if first_adjust:
            after = [h for h in hours if h['hour'] >= first_adjust['time']]
            back = next((h for h in after if h['in_zone'] == 'yes'), None)
            print(f"\nFirst ADJUST at {first_adjust['time']}; pH back in its zone: {back['hour'] if back else 'not within the window'}")
        trims = [number({'x': r['trim_ppm']}, 'x') for r in rows if r['event'] == 'ADJUST']
        steps = [b - a for a, b in zip([0.0] + trims, trims) if a is not None and b is not None]
        reversals = sum(1 for a, b in zip(steps, steps[1:]) if a * b < 0)
        print(f'Direction changes of the correction: {reversals}')
    marks = [(t, l.split(';')[0].split(':')[2], {'ADJUST': '#c0504d', 'WAIT': '#4f81bd', 'LIMIT': '#000000'}.get(
        l.split(';')[0].split(':')[2], '#7f7f7f')) for t, l in events]
    plot(export, clock, t0, t1, os.path.join(args.out, 'phco2.png'), events=marks)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('mode', choices=['conditions', 'window', 'phco2'])
    parser.add_argument('export', help='JSON export of the front-end (Data page)')
    parser.add_argument('--from', dest='start', help='start, e.g. "2026-12-11 20:00" (local time)')
    parser.add_argument('--to', dest='end', help='end, e.g. "2026-12-12 08:00"')
    parser.add_argument('--settle-h', type=float, default=2.0, help='hours left out at the start of each condition (default 2)')
    parser.add_argument('--tz', default='America/Toronto', help='time zone of the dates (default America/Toronto = Sherbrooke)')
    parser.add_argument('--out', default='analysis', help='output folder (default "analysis")')
    args = parser.parse_args()
    export = Export(args.export)
    clock = Clock(args.tz)
    {'conditions': run_conditions, 'window': run_window, 'phco2': run_phco2}[args.mode](args, export, clock)


if __name__ == '__main__':
    main()