#!/usr/bin/env python3
"""Audit the approved Issue #24 Phase A archives and render report figures."""

import argparse
from collections import Counter
import csv
import ctypes
from dataclasses import dataclass
from html import escape
import json
import math
import os
from pathlib import Path
from statistics import fmean, stdev
import struct
from tempfile import TemporaryDirectory
import zlib

from results import cpu_metrics, digest, job_metrics, latency_metrics, summarize


POLICIES = {
    'equal-weight': ('Equal Weight', '#68758b', (100, 100)),
    'balanced': ('Balanced', '#2879a4', (100, 100)),
    'app': ('Weight to App', '#14856f', (100, 400)),
    'agent': ('Weight to Agent', '#ad5b2a', (400, 100)),
}
ROLES = ('agent', 'app')
CPU_SHA = '7c9ace9730100cd460f9e69d4f731580e64324fa4dc19ea90b605064aba6bd04'
CHROME_SHA = 'd751a0f49dee7a8128a69d396555d8daba6f680aba2d62645ae68f018fb84d24'
MEASUREMENT_HEAD = 'fdd3ba961dfa5d77ce5485c90f39e316d7f941b4'
CSV_FILES = {'trials.csv', 'responses.csv', 'jobs.csv', 'controller.csv',
             'metric_validity.csv', 'summary.csv', 'data_errors.csv'}
CHART_METRICS = {
    'share': tuple(f'{role}_{metric}' for role in ROLES for metric in
                   ('observed_share_percent', 'theory_share_percent', 'cpu_percent')),
    'idle': ('agent_cpu_percent', 'app_cpu_percent', 'agent_observed_share_percent'),
    'responsive': ('app_mean_ms', 'app_p95_ms', 'agent_jobs_per_s', 'agent_mean_job_ms',
                   'agent_observed_share_percent', 'app_observed_share_percent',
                   'agent_completed_jobs', 'agent_failed_jobs', 'agent_boundary_jobs'),
    'control': ('app_mean_ms', 'app_p95_ms', 'app_positive_control_pass',
                'agent_completed_jobs', 'agent_failed_jobs', 'agent_boundary_jobs'),
}


def check(condition, message):
    if not condition:
        raise ValueError(message)


def csv_rows(path):
    with path.open(encoding='utf-8', newline='') as stream:
        return list(csv.DictReader(stream))


def json_rows(path):
    with path.open(encoding='utf-8') as stream:
        return [json.loads(line) for line in stream]


def agrees(actual, expected):
    return math.isclose(float(actual), expected, rel_tol=1e-10, abs_tol=1e-9)


def audit_trial(path, condition, content_sha):
    trial = json.loads(path.read_text(encoding='utf-8'))
    config = trial['config']
    window = trial['window']
    checks = trial['measurement_checks']
    source = trial['provenance']
    metrics = trial['metrics']
    expected_workload = {'share': ('spin', 'spin'), 'idle': ('spin', 'idle'),
                         'responsive': ('compile', 'chrome'), 'control': ('compile', 'chrome')}
    experiment = 'responsive' if condition == 'control' else condition
    check(trial['phase'] == 'A' and trial['status'] == 'ok' and trial['experiment'] == experiment
          and trial['condition'] == ('app-idle' if condition == 'idle' else 'contended')
          and trial['worker_window_verified'] and not trial.get('cleanup_errors')
          and all(checks[key]['status'] == 'passed' for key in ('start', 'end', 'environment')),
          f'{path}: unexpected trial status, condition or measurement window evidence')
    check(source['benchmark_git_sha'] == config['source_revision'] == MEASUREMENT_HEAD
          and source['content_sha256'] == content_sha == digest(source['files_sha256']),
          f'{path}: unexpected measurement provenance')
    check((config['cpu'], config['warmup_s'], config['seconds']) == (2, 5, 30)
          and window['start_ns'] - window['warmup_ns'] == 5_000_000_000
          and window['end_ns'] - window['start_ns'] == 30_000_000_000
          and (config['agent'], config['app']) == expected_workload[condition],
          f'{path}: unexpected measurement settings')
    for sample in (trial['first'], trial['last']):
        groups = [sample[role]['group'] for role in ROLES]
        parents = {Path(group['ControlGroup']).parent for group in groups}
        check(parents == {Path('/') / Path(sample['parent']).relative_to('/sys/fs/cgroup')}
              and {group['Id'] for group in groups} == set(sample['parent_children']),
              f'{path}: expected two sibling cgroups')
        for role, weight in zip(ROLES, POLICIES[trial['policy']][2], strict=True):
            settings = sample[role]['group_settings']
            quotas = [quota for quota in settings['cpu_max'].values() if quota is not None]
            check(settings['weight'] == weight and quotas
                  and all(quota == 'max 100000' for quota in quotas),
                  f'{path}: unexpected kernel cpu.weight or cpu.max for {role}')
    values = cpu_metrics(trial)
    if condition == 'idle':
        check(values['app_usage_usec'] == 0, f'{path}: idle App used CPU')
    if condition in ('responsive', 'control'):
        check(config['interval_s'] == 0.8 and config['delay_ms'] == (150 if condition == 'control' else 0),
              f'{path}: unexpected Chrome settings')
        responses = json_rows(path.parent / 'app-responses.jsonl')
        values.update(latency_metrics(responses, 37, start_ns=window['start_ns'], interval_ns=800_000_000))
        check((values['app_samples'], values['app_failed'], values['app_missing']) == (37, 0, 0)
              and all(agrees(row['latency_ms'], row['callback_ms'] - row['event_ms'])
                      for row in responses if row['phase'] == 'measurement' and row['status'] == 'ok'),
              f'{path}: unexpected response counts or DOM-to-frame timing')
        jobs = json_rows(path.parent / 'agent-jobs.jsonl')
        values.update(job_metrics(jobs, window))
        check(all(job['status'] == 'ok' and job['returncode'] == 0 for job in jobs),
              f'{path}: failed GCC work in raw log')
        if condition == 'control':
            check(metrics['app_positive_control_pass'] == 1 and values['app_p95_ms'] >= 120,
                  f'{path}: positive control failed')
    for name, value in values.items():
        check(agrees(metrics[name], value), f'{path}: raw data disagree with recorded {name}')
    return trial


@dataclass
class Estimate:
    trials: list
    mean: float
    sd: float | None

    @classmethod
    def from_trials(cls, values):
        return cls(values, fmean(values), stdev(values) if len(values) > 1 else None)


def audit_archive(root, archived_csv, inputs, content_sha):
    archive = root / archived_csv
    sources = [root / name for name in inputs]
    with TemporaryDirectory(prefix='arg24-reexport-') as scratch:
        rerun = Path(scratch) / 'csv'
        summarize(sources, rerun)
        for name in sorted(CSV_FILES):
            check((archive / name).read_bytes() == (rerun / name).read_bytes(),
                  f'{archive / name}: regenerated CSV differs')
    check(not csv_rows(archive / 'data_errors.csv'), f'{archive}: raw data errors')
    check(not csv_rows(archive / 'controller.csv'), f'{archive}: unexpected Controller data')
    trial_rows = csv_rows(archive / 'trials.csv')
    csv_trials = {row['trial']: row for row in trial_rows}
    validity = csv_rows(archive / 'metric_validity.csv')
    states = {(row['trial'], row['metric']): row for row in validity}
    check(len(states) == len(validity) and all(
        all(row[field] == 'True' for field in ('collected', 'valid', 'comparable')) for row in validity
    ), f'{archive}: duplicate or non-comparable metric records')
    summaries = csv_rows(archive / 'summary.csv')
    estimates, audit, seen = {}, {}, set()
    for source, condition in zip(sources, inputs.values(), strict=True):
        expected = {'balanced': 1} if condition == 'control' else dict.fromkeys(POLICIES, 3)
        trials = {path: audit_trial(path, condition, content_sha) for path in sorted(source.glob('*/trial.json'))}
        check(Counter(trial['policy'] for trial in trials.values()) == expected,
              f'{source}: unexpected repetitions per policy')
        for path, trial in trials.items():
            key = str(path.parent)
            seen.add(key)
            row = csv_trials[key]
            check(row['status'] == 'ok' and row['benchmark_sha256'] == content_sha,
                  f'{key}: unexpected archived trial status or identity')
        for policy, count in expected.items():
            members = sorted(((path, trial) for path, trial in trials.items() if trial['policy'] == policy),
                             key=lambda item: item[1]['repeat'])
            check([trial['repeat'] for _, trial in members] == list(range(1, count + 1)),
                  f'{source}: unexpected repeat IDs for {policy}')
            for metric in CHART_METRICS[condition]:
                values = []
                for path, trial in members:
                    key = str(path.parent)
                    value = trial['metrics'][metric]
                    check(agrees(states[key, metric]['value'], value) and agrees(csv_trials[key][metric], value),
                          f'{key}: exported values disagree for {metric}')
                    values.append(value)
                estimate = Estimate.from_trials(values)
                delay = {'control': '150.0', 'responsive': '0'}.get(condition, '')
                experiment = 'responsive' if condition == 'control' else condition
                matches = [row for row in summaries if (row['phase'], row['experiment'], row['policy'],
                           row['delay_ms'], row['metric'], row['benchmark_sha256']) ==
                           ('A', experiment, policy, delay, metric, content_sha)]
                check(len(matches) == 1, f'{archive}: ambiguous summary for {condition}/{policy}/{metric}')
                row = matches[0]
                check(int(row['n']) == int(row['trials']) == int(row['ok']) == count
                      and not any(int(row[field]) for field in ('excluded', 'n_partial', 'n_failed'))
                      and agrees(row['mean'], estimate.mean)
                      and (row['sample_stdev'] == '' if estimate.sd is None else
                           agrees(row['sample_stdev'], estimate.sd)),
                      f'{archive}: summary differs for {condition}/{policy}/{metric}')
                estimates[condition, policy, metric] = estimate
        records = list(trials.values())
        configs = [record['config'] for record in records]
        environment = records[0]['environment']
        check(all(config == configs[0] for config in configs)
              and all(record['environment'] == environment for record in records),
              f'{source}: mixed settings or environment')
        fields = ('app_expected', 'app_samples', 'app_failed', 'app_missing',
                  'agent_completed_jobs', 'agent_failed_jobs', 'agent_boundary_jobs')
        audit[condition] = dict(source=str(source), csv=str(archive), csv_files_matched=len(CSV_FILES),
                                benchmark_sha256=content_sha, benchmark_git_sha=MEASUREMENT_HEAD,
                                environment=environment, settings=configs[0], status={'ok': len(records)},
                                repetitions=expected, first_utc=min(t['created_utc'] for t in records),
                                last_utc=max(t['created_utc'] for t in records),
                                counts={field: sum(t['metrics'].get(field, 0) for t in records)
                                        for field in fields if field in records[0]['metrics']})
    check(seen == set(csv_trials) and len(seen) == len(trial_rows), f'{archive}: unexpected archived trials')
    return estimates, audit, len(validity)


class Plot:
    width, height = 960, 600
    left, right, top, bottom = 122, 920, 126, 454
    ink, subdued, grid = '#152438', '#40546a', '#dce5ed'

    def __init__(self, title, subtitle, ylabel, ticks):
        self.maximum = ticks[-1]
        self.parts = [f'<svg xmlns="http://www.w3.org/2000/svg" width="8in" height="5in" '
                      f'viewBox="0 0 {self.width} {self.height}" role="img">',
                      f'<title>{escape(title)}</title><desc>{escape(subtitle)}</desc>',
                      '<g font-family="DejaVu Sans, sans-serif">']
        self.rect(0, 0, self.width, self.height, '#ffffff')
        self.text(40, 33, 'ARG EVALUATION  /  PHASE A', 13, color='#2879a4', bold=True)
        self.text(40, 66, title, 30, bold=True)
        self.text(40, 91, subtitle, 15, color=self.subdued)
        for tick in ticks:
            y = self.y(tick)
            self.line(self.left, y, self.right, y, self.subdued if tick == 0 else self.grid)
            self.text(self.left - 11, y + 5, f'{tick:g}', 13, 'end')
        self.text(43, (self.top + self.bottom) / 2, ylabel, 16, 'middle', bold=True,
                  attrs=f'transform="rotate(-90 43 {(self.top + self.bottom) / 2})"')

    def y(self, value):
        return self.bottom - value * (self.bottom - self.top) / self.maximum

    def centers(self, count):
        return [self.left + (i + 0.5) * (self.right - self.left) / count for i in range(count)]

    def text(self, x, y, value, size, anchor='start', color=None, bold=False, attrs=''):
        self.parts.append(f'<text x="{x:g}" y="{y:g}" text-anchor="{anchor}" '
                          f'font-size="{size}" font-weight="{700 if bold else 400}" '
                          f'fill="{color or self.ink}" {attrs}>{escape(str(value))}</text>')

    def rect(self, x, y, width, height, fill, attrs=''):
        self.parts.append(f'<rect x="{x:g}" y="{y:g}" width="{width:g}" height="{height:g}" '
                          f'fill="{fill}" {attrs}/>')

    def line(self, x1, y1, x2, y2, color, width=1, attrs=''):
        self.parts.append(f'<line x1="{x1:g}" y1="{y1:g}" x2="{x2:g}" y2="{y2:g}" '
                          f'stroke="{color}" stroke-width="{width}" {attrs}/>')

    def points(self, x, estimate):
        if estimate.sd is None:
            offsets = [0]
        else:
            lo, hi = (self.y(estimate.mean + estimate.sd), self.y(estimate.mean - estimate.sd))
            self.line(x, lo, x, hi, self.ink, 2)
            for y in (lo, hi):
                self.line(x - 7, y, x + 7, y, self.ink, 2)
            offsets = [-18, 0, 18]
        for offset, value in zip(offsets, estimate.trials, strict=True):
            self.parts.append(f'<circle cx="{x + offset:g}" cy="{self.y(value):g}" r="3.7" '
                              f'fill="#ffffff" stroke="{self.ink}" stroke-width="1.5"/>')

    def bar(self, x, width, estimate, color):
        top = self.y(estimate.mean)
        self.rect(x - width / 2, top, width, self.bottom - top, color,
                  'fill-opacity="0.75"')
        self.points(x, estimate)

    def note(self, line, y=548):
        self.text(40, y, line, 14, color=self.subdued)

    def write(self, path):
        path.write_text('\n'.join([*self.parts, '</g></svg>', '']), encoding='utf-8')


def percent_change(value, reference):
    return 100 * (value - reference) / reference


def single_chart(data, experiment, metric, title, subtitle, ylabel, ticks, precision, comparison=False):
    plot = Plot(title, subtitle, ylabel, ticks)
    baseline = data[experiment, 'balanced', metric].mean
    for x, (key, (label, color, _)) in zip(plot.centers(4), POLICIES.items(), strict=True):
        estimate = data[experiment, key, metric]
        plot.bar(x, 86, estimate, color)
        highest = max(estimate.trials + [estimate.mean + estimate.sd])
        plot.text(x, plot.y(highest) - 11, f'{estimate.mean:.{precision}f}', 16, 'middle', bold=True)
        plot.text(x, 480, label, 15, 'middle', bold=True)
        if comparison:
            delta = percent_change(estimate.mean, baseline)
            change = f'{delta:+.1f}%' if delta else '0.0%'
            plot.text(x, 505, 'reference' if key == 'balanced' else change, 14, 'middle')
    plot.text((plot.left + plot.right) / 2, 529, 'CPUWeight policy', 13, 'middle', plot.subdued)
    plot.note('Bars: trial means. Whiskers: sample SD. Dots: individual trials. n = 3 per policy.')
    return plot


def share_chart(data, experiment):
    sustained = experiment == 'share'
    title = 'CPU Share under Contention' if sustained else 'CPU Share with Chrome and GCC'
    subtitle = ('Two continuous C CPU-bound workers on the same logical CPU' if sustained else
                'Intermittent Chrome input and a continuous loop of local GCC jobs on the same CPU')
    plot = Plot(title, subtitle, 'Observed CPU Share (%)', list(range(0, 101, 20)))
    for x, (key, (label, color, _)) in zip(plot.centers(4), POLICIES.items(), strict=True):
        agent, app = (data[experiment, key, f'{role}_observed_share_percent'] for role in ROLES)
        boundary = plot.y(agent.mean)
        plot.rect(x - 48, boundary, 96, plot.bottom - boundary, color, 'fill-opacity="0.76"')
        plot.rect(x - 48, plot.top, 96, boundary - plot.top, color, 'fill-opacity="0.22"')
        plot.points(x, agent)
        if sustained:
            theory = plot.y(data[experiment, key, 'agent_theory_share_percent'].mean)
            plot.line(x - 64, theory, x - 49, theory, plot.ink, 1.8, 'stroke-dasharray="4 3"')
            plot.line(x + 49, theory, x + 64, theory, plot.ink, 1.8, 'stroke-dasharray="4 3"')
        plot.text(x, 480, label, 15, 'middle', bold=True)
        plot.text(x, 500, f'{agent.mean:.2f}%  /  {app.mean:.2f}%', 14, 'middle')
        plot.text(x, 519, f'SD {agent.sd:.3f} / {app.sd:.3f} pp', 11, 'middle', plot.subdued)
    plot.rect(40, 532, 16, 12, '#52667c')
    plot.text(63, 543, 'Agent (lower segment)', 13)
    plot.rect(250, 532, 16, 12, '#ccd6df')
    plot.text(273, 543, 'App (upper segment)', 13)
    if sustained:
        plot.line(457, 538, 484, 538, plot.ink, 1.8, 'stroke-dasharray="4 3"')
        plot.text(491, 543, 'CPUWeight prediction', 13)
    plot.text(plot.right, 543, 'CPUWeight policy', 13, 'end', plot.subdued)
    plot.note('Whiskers: sample SD at the split. Dots: individual trial splits. n = 3 per policy.', 565)
    return plot


def positive_control(data):
    plot = Plot('Positive Control Validation',
                'Balanced policy  |  Chrome timing method check  |  independent control trial',
                'Response Latency (ms)', list(range(0, 201, 40)))
    y = plot.y(120)
    plot.line(plot.left, y, plot.right, y, '#ad5b2a', 2, 'stroke-dasharray="7 5"')
    plot.text(plot.left + 12, y - 10, '120 ms P95 pass threshold', 13, color='#8c4620', bold=True)
    for x, (experiment, label) in zip(plot.centers(2), [
        ('responsive', 'No injected delay'), ('control', '150 ms injected delay')
    ], strict=True):
        for offset, metric, color in [(-42, 'app_mean_ms', '#80b0cc'), (42, 'app_p95_ms', '#2879a4')]:
            estimate = data[experiment, 'balanced', metric]
            plot.bar(x + offset, 65, estimate, color)
            highest = max(estimate.trials + [estimate.mean + (estimate.sd or 0)])
            plot.text(x + offset, plot.y(highest) - 10, f'{estimate.mean:.2f}', 14, 'middle', bold=True)
        plot.text(x, 480, label, 15, 'middle', bold=True)
        note = 'n = 3 trials' if experiment == 'responsive' else 'n = 1 trial  |  37/37 slots  |  PASS'
        plot.text(x, 503, note, 14, 'middle')
    plot.rect(40, 528, 16, 12, '#80b0cc')
    plot.text(63, 539, 'Mean', 13)
    plot.rect(136, 528, 16, 12, '#2879a4')
    plot.text(159, 539, 'P95', 13)
    plot.text(plot.right, 539, 'Injected delay', 13, 'end', plot.subdued)
    plot.note('Whiskers: sample SD when n = 3. Dots: individual trials. The single control has no SD.', 565)
    return plot


def function(library, name, returns, *arguments):
    method = getattr(library, name)
    method.restype, method.argtypes = returns, arguments
    return method


class RsvgRectangle(ctypes.Structure):
    _fields_ = [(name, ctypes.c_double) for name in ('x', 'y', 'width', 'height')]


def render_png(svg, png):
    """Rasterize via Ubuntu's installed librsvg and Cairo and record the physical DPI."""
    cairo, rsvg, gobject = (ctypes.CDLL(name) for name in
                            ('libcairo.so.2', 'librsvg-2.so.2', 'libgobject-2.0.so.0'))
    ptr, int_, string = ctypes.c_void_p, ctypes.c_int, ctypes.c_char_p
    load = function(rsvg, 'rsvg_handle_new_from_file', ptr, string, ptr)
    render = function(rsvg, 'rsvg_handle_render_document', int_, ptr, ptr,
                      ctypes.POINTER(RsvgRectangle), ptr)
    surface_create = function(cairo, 'cairo_image_surface_create', ptr, int_, int_, int_)
    context_create = function(cairo, 'cairo_create', ptr, ptr)
    write = function(cairo, 'cairo_surface_write_to_png', int_, ptr, string)
    handle = load(os.fsencode(svg), None)
    check(handle, f'{svg}: librsvg could not open the figure')
    width, height = 2400, 1500
    surface = surface_create(0, width, height)
    context = context_create(surface)
    try:
        check(render(handle, context, ctypes.byref(RsvgRectangle(0, 0, width, height)), None),
              f'{svg}: librsvg could not render the figure')
        check(write(surface, os.fsencode(png)) == 0, f'{png}: Cairo could not write PNG')
    finally:
        function(cairo, 'cairo_destroy', None, ptr)(context)
        function(cairo, 'cairo_surface_destroy', None, ptr)(surface)
        function(gobject, 'g_object_unref', None, ptr)(handle)
    pixels_per_meter = round(300 / 0.0254)
    physical = b'pHYs' + struct.pack('>IIB', pixels_per_meter, pixels_per_meter, 1)
    chunk = struct.pack('>I', len(physical) - 4) + physical + struct.pack('>I', zlib.crc32(physical))
    raw = png.read_bytes()
    # Cairo emits no pHYs. PNG stores the 13-byte IHDR first, including a length and CRC.
    check(raw[:16] == b'\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR', f'{png}: unexpected PNG header')
    png.write_bytes(raw[:33] + chunk + raw[33:])


def write_figures(output, data):
    figures = {
        'figure-01-cpu-share-contention': share_chart(data, 'share'),
        'figure-02-idle-cpu-utilization': single_chart(
            data, 'idle', 'agent_cpu_percent', 'Idle CPU Utilization',
            'One CPU-bound C Agent, with the App scope intentionally idle',
            'Agent CPU Utilization (%)', list(range(0, 101, 20)), 2),
        'figure-03-app-mean-latency': single_chart(
            data, 'responsive', 'app_mean_ms', 'Application Mean Response Latency',
            'Chrome DOM click to the next animation-frame callback',
            'Mean Response Latency (ms)', [0, 3, 6, 9, 12, 15], 2),
        'figure-04-app-p95-latency': single_chart(
            data, 'responsive', 'app_p95_ms', 'Application P95 Response Latency',
            'Trial-level P95  |  percentage change relative to Balanced',
            'P95 Response Latency (ms)', [0, 8, 16, 24, 32], 2, True),
        'figure-05-agent-throughput': single_chart(
            data, 'responsive', 'agent_jobs_per_s', 'Agent Workload Throughput',
            'GCC jobs fully completed inside the 30 s window  |  change relative to Balanced',
            'Completed GCC Jobs per Second', [0, 0.4, 0.8, 1.2, 1.6], 3, True),
        'figure-06-agent-completion-time': single_chart(
            data, 'responsive', 'agent_mean_job_ms', 'Agent Workload Completion Time',
            'Elapsed time for successful GCC jobs fully inside each measurement window',
            'Mean GCC Job Completion Time (ms)', [0, 200, 400, 600, 800, 1000], 2),
        'figure-07-cpu-share-chrome-gcc': share_chart(data, 'responsive'),
        'figure-08-positive-control': positive_control(data),
    }
    app = data['responsive', 'app', 'app_p95_ms'].mean
    agent = data['responsive', 'agent', 'app_p95_ms'].mean
    figures['figure-04-app-p95-latency'].note(
        f'Weight to App vs Weight to Agent: {app - agent:+.2f} ms '
        f'({percent_change(app, agent):+.1f}%).', 574)
    figures['figure-07-cpu-share-chrome-gcc'].note(
        'The browser is not continuously runnable between scheduled inputs.', 587)
    for stem, plot in figures.items():
        svg = output / f'{stem}.svg'
        plot.write(svg)
        render_png(svg, output / f'{stem}.png')


def write_figure_data(output, data):
    with (output / 'figure-data.csv').open('w', newline='', encoding='utf-8') as stream:
        writer = csv.writer(stream)
        writer.writerow(('experiment', 'benchmark_sha256', 'policy', 'metric', 'n', 'mean', 'sample_stdev',
                         'change_vs_balanced_percent', 'trial_1', 'trial_2', 'trial_3'))
        for (condition, policy, metric), estimate in data.items():
            reference = data[condition, 'balanced', metric].mean
            change = percent_change(estimate.mean, reference) if reference and condition != 'control' else None
            version = CPU_SHA if condition in ('share', 'idle') else CHROME_SHA
            writer.writerow((condition, version, policy, metric, len(estimate.trials), estimate.mean, estimate.sd,
                             change, *estimate.trials, *[''] * (3 - len(estimate.trials))))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cpu-run', type=Path, required=True, help='approved CPU Share and idle archive')
    parser.add_argument('--responsive-run', type=Path, required=True, help='approved Chrome and GCC archive')
    parser.add_argument('--output', type=Path, required=True, help='new figure directory outside source archives')
    args = parser.parse_args()
    cpu_root, chrome_root, output = (path.resolve() for path in (args.cpu_run, args.responsive_run, args.output))
    if output.exists() or any(output.is_relative_to(source) for source in (cpu_root, chrome_root)):
        parser.error('--output must be new and outside both measurement archives')
    try:
        cpu, cpu_audit, cpu_metrics_count = audit_archive(
            cpu_root, 'csv-cpu', {'A-share': 'share', 'A-idle': 'idle'}, CPU_SHA)
        chrome, chrome_audit, chrome_metrics_count = audit_archive(
            chrome_root, 'csv-responsive', {'A-responsive': 'responsive', 'A-chrome-control': 'control'}, CHROME_SHA)
        data = cpu | chrome
        output.mkdir(mode=0o700)
        write_figures(output, data)
        write_figure_data(output, data)
        audit = {'experiments': cpu_audit | chrome_audit,
                 'comparable_metric_rows': {'csv-cpu': cpu_metrics_count, 'csv-responsive': chrome_metrics_count}}
        (output / 'verification.json').write_text(json.dumps(audit, indent=2) + '\n', encoding='utf-8')
        print(f'Verified 14 archived CSV files. Wrote 8 PNG/SVG pairs to {output}.')
    except (OSError, ValueError, KeyError, RuntimeError) as error:
        parser.exit(1, f'{error}\n')


if __name__ == '__main__':
    main()
