"""Deterministic benchmark checks that require no systemd or Chrome session."""

import csv
import errno
import json
import os
import signal
import subprocess
import tempfile
import time
import unittest
from contextlib import nullcontext
from copy import deepcopy
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

from benchmark import (await_phase_a_cleanup, await_probe_ready, check_prepared, chrome_cleanup_resources,
                       collect_chrome, collect_controller, collect_metrics, finish_phase_a, measure, pending_unit,
                       new_record, ordinary, phase_a, phase_a_trial, prepare, presets, provenance, record_trial,
                       snapshot, verify_chrome)
from chrome_probe import PROBE_READY_SECONDS, click, collect, connect, open_http, prepare_probe
from evidence import (check_pair, chrome_tree, counters, inspect_pair, reattach_chrome,
                      restore_chrome_affinity, scope_members)
from results import controller_metrics, cpu_metrics, job_metrics, latency_metrics, set_metrics, summarize
from workload import SECOND, write_json


class MetricsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.path = Path(self.tmp.name)

    def test_share_from_real_counter_format(self):
        sample = self.path / 'cpu.stat'
        sample.write_text('usage_usec 1800000\nuser_usec 1700000\nsystem_usec 100000\n')
        self.assertEqual(counters(self.path)['cpu_stat']['usage_usec'], 1_800_000)
        record = {'experiment': 'share', 'cpu_start': {}, 'cpu_end': {}, 'first': {}, 'last': {}}
        for role, weight, delta in [('agent', 100, 600_000), ('app', 400, 1_800_000)]:
            record['first'][role] = {'group_inode': 1}
            record['last'][role] = {'group_settings': {'weight': weight}}
            for boundary, instant, usage in [('cpu_start', SECOND, 5000), ('cpu_end', 4 * SECOND, 5000 + delta)]:
                record[boundary][role] = {'cpu_stat': {'usage_usec': usage}, 'inode': 1,
                                          'read_before_ns': instant, 'read_after_ns': instant}
        measured = cpu_metrics(record)
        self.assertEqual(measured['agent_cpu_percent'], 20)
        self.assertEqual(measured['agent_observed_share_percent'], 25)
        self.assertEqual(measured['app_observed_share_percent'], 75)
        self.assertEqual(measured['agent_theory_share_percent'], 20)
        self.assertEqual(measured['app_theory_share_percent'], 80)
        idle = deepcopy(record)
        idle['experiment'] = 'idle'
        idle['cpu_end']['agent']['cpu_stat']['usage_usec'] = 2_705_000
        idle['cpu_end']['app']['cpu_stat']['usage_usec'] = 5000
        self.assertEqual(cpu_metrics(idle)['agent_cpu_percent'], 90)
        self.assertEqual(cpu_metrics(idle)['agent_observed_share_percent'], 100)
        self.assertNotIn('agent_theory_share_percent', cpu_metrics(idle))
        for key in ('cpu_start', 'cpu_end'):
            record[f'scope_{key}'] = deepcopy(record[key])
        for role in ('agent', 'app'):
            record['first'][role]['scope_inode'] = 1
            record['scope_cpu_end'][role]['memory_current_bytes'] = 4 * 2**20
        self.assertEqual(cpu_metrics(record)['agent_scope_usage_usec'], 600_000)
        self.assertEqual(cpu_metrics(record)['agent_scope_memory_mib'], 4)
        for role in ('agent', 'app'):
            record['cpu_end'][role]['cpu_stat']['usage_usec'] = 5000
        self.assertIsNone(cpu_metrics(record)['agent_observed_share_percent'])
        record['cpu_end']['app']['cpu_stat']['usage_usec'] = 4999
        with self.assertRaisesRegex(RuntimeError, 'went backwards'):
            cpu_metrics(record)

    def test_invalid_kernel_counter_is_failed(self):
        for invalid in ('user_usec 1\n', 'usage_usec x\n', 'usage_usec -2\n',
                        'usage_usec 1\nusage_usec 2\n'):
            with self.subTest(cpu_stat=invalid):
                (self.path / 'cpu.stat').write_text(invalid)
                record = new_record('A', 'share', 'app', 1, 'contended', {}, {})
                with record_trial(self.path, record):
                    counters(self.path)
                self.assertEqual(json.loads((self.path / 'trial.json').read_text())['status'], 'failed')

    def test_latency_nearest_rank_and_all_unsuccessful_slots(self):
        samples = [{'phase': 'measurement', 'status': 'ok', 'latency_ms': i, 'sample_id': i,
                    'planned_ns': i * SECOND} for i in range(1, 21)]
        samples.extend([{'phase': 'measurement', 'status': 'failed', 'sample_id': 21, 'planned_ns': 21 * SECOND},
                        {'phase': 'measurement', 'status': 'missing', 'sample_id': 22, 'planned_ns': 22 * SECOND},
                        {'phase': 'warmup', 'status': 'ok', 'latency_ms': 1000}])
        result = latency_metrics(samples, 23, start_ns=SECOND, interval_ns=SECOND)
        self.assertEqual((result['app_samples'], result['app_failed'], result['app_missing']), (20, 1, 2))
        self.assertEqual((result['app_mean_ms'], result['app_p95_ms']), (10.5, 19))
        self.assertIsNone(latency_metrics([], 2)['app_p95_ms'])
        with self.assertRaisesRegex(RuntimeError, 'duplicate'):
            latency_metrics([samples[0], samples[0]], 2)
        with self.assertRaisesRegex(RuntimeError, 'measurement slot'):
            latency_metrics([samples[1]], 1, start_ns=SECOND, interval_ns=SECOND)
        with self.assertRaisesRegex(RuntimeError, 'invalid Chrome response delay'):
            latency_metrics([{**samples[0], 'latency_ms': float('nan')}], 1)

    def test_job_boundaries_and_controller_units(self):
        jobs = [{'start_ns': begin * SECOND, 'end_ns': end * SECOND, 'status': status}
                for begin, end, status in [(0, 2, 'ok'), (2, 3, 'ok'), (3, 5, 'failed'), (8, 11, 'ok')]]
        metrics = job_metrics(jobs, {'start_ns': SECOND, 'end_ns': 9 * SECOND})
        self.assertEqual(metrics, {'agent_completed_jobs': 1, 'agent_jobs_per_s': 0.125, 'agent_mean_job_ms': 1000,
                                   'agent_failed_jobs': 1, 'agent_boundary_jobs': 2})
        samples = [{'cpu_ticks': cpu, 'ticks_per_second': 100, 'rss_bytes': rss * 2**20, 'monotonic_ns': t * SECOND}
                   for t, cpu, rss in [(1, 25, 4), (2, 50, 6), (3, 75, 8)]]
        metrics = controller_metrics(samples)
        self.assertEqual(metrics['controller_cpu_percent'], 25)
        self.assertEqual(metrics['controller_cpu_seconds'], 0.5)
        self.assertEqual(metrics['controller_rss_mean_mib'], 6)
        self.assertEqual(metrics['controller_rss_peak_mib'], 8)

    def test_export_keeps_partial_trials_and_separates_phase_and_control(self):
        data = [('A', 0, 10, 'ok'), ('A', 0, 14, 'partial'), ('A', 0, 100, 'failed'),
                ('A', 150, 50, 'ok'), ('B', 0, 90, 'ok')]
        for repeat, (phase, delay, value, status) in enumerate(data, 1):
            workspace = self.path / str(repeat)
            workspace.mkdir()
            record = new_record(phase, 'responsive', 'balanced', repeat, 'contended',
                                {'cpu': 2, 'seconds': 1, 'interval_s': 0.5, 'delay_ms': delay}, {})
            if repeat == 2:
                record['window'] = {'warmup_ns': 0, 'start_ns': SECOND, 'end_ns': 2 * SECOND}
                for role in ('agent', 'app'):
                    write_json(workspace / f'{role}-done.json', {'status': 'ok', 'monotonic_ns': 2 * SECOND})
            with record_trial(workspace, record):
                record['status'] = status
                record['provenance'] = {'content_sha256': 'fixture'}
                set_metrics(record, {'agent_cpu_percent': value}, valid=status != 'failed')
                set_metrics(record, {'app_expected': 2, 'app_missing': int(status != 'ok')})
        samples = [{'sample_id': SECOND, 'planned_ns': SECOND, 'phase': 'measurement', 'status': 'missing'},
                   {'sample_id': 1_500_000_000, 'planned_ns': 1_500_000_000,
                    'phase': 'measurement', 'status': 'ok', 'latency_ms': 5}]
        (self.path / '2' / 'app-responses.jsonl').write_text('\n'.join(map(json.dumps, samples)) + '\n')
        export = self.path / 'csv'
        summarize([self.path], export)
        with (export / 'trials.csv').open() as stream:
            rows = list(csv.DictReader(stream))
        self.assertEqual([row['status'] for row in rows], ['ok', 'partial', 'failed', 'partial', 'ok'])
        with (export / 'summary.csv').open() as stream:
            groups = {(row['phase'], row['delay_ms'], row['metric']): row for row in csv.DictReader(stream)}
        group = groups['A', '0', 'agent_cpu_percent']
        self.assertEqual((group['n'], group['n_partial'], group['failed'], float(group['mean'])), ('2', '1', '1', 12.0))
        self.assertAlmostEqual(float(group['sample_stdev']), 2**1.5)
        self.assertEqual(groups['A', '0', 'app_missing']['n_failed'], '1')
        self.assertEqual(groups['A', '150', 'agent_cpu_percent']['mean'], '50')
        self.assertEqual(groups['B', '0', 'agent_cpu_percent']['mean'], '90')
        with (export / 'responses.csv').open() as stream:
            self.assertEqual(next(csv.DictReader(stream))['status'], 'missing')

    def test_export_preserves_valid_rows_after_truncated_log(self):
        record = new_record('A', 'share', 'app', 1, 'contended', {}, {})
        write_json(self.path / 'trial.json', record)
        (self.path / 'app-responses.jsonl').write_text('{"sample_id":1,"planned_ns":1,"phase":"measurement","status":"missing"}\n{"partial":')
        export = self.path / 'csv'
        summarize([self.path], export)
        with (export / 'trials.csv').open() as stream:
            trial = next(csv.DictReader(stream))
        self.assertEqual(trial['status'], 'failed')
        self.assertIn('app-responses.jsonl:2', trial['error'])
        with (export / 'responses.csv').open() as stream:
            self.assertEqual(next(csv.DictReader(stream))['status'], 'missing')

    def test_phase_a_rotates_all_policies_without_launching_scopes(self):
        output = self.path / 'run'
        args = SimpleNamespace(repeats=3, policies=('equal-weight', 'balanced', 'app', 'agent'),
                               seed=24, output=output, experiment='share')
        config = {'condition': 'contended', 'gcc': 'gcc'}
        weights = {'balanced': (100, 100), 'app': (100, 400), 'agent': (400, 100)}
        with (patch('benchmark.exclusive_session', return_value=nullcontext({})),
              patch('benchmark.metadata', return_value=config), patch('benchmark.presets', return_value=weights),
              patch('benchmark.prepare', side_effect=lambda directory, _config: directory.mkdir()),
              patch('benchmark.phase_a_trial') as trial):
            self.assertEqual(phase_a(args), 0)
        schedule = json.loads((output / 'schedule.json').read_text())['policies_in_order']
        self.assertEqual(len(trial.call_args_list), 12)
        self.assertEqual(len({sequence[0] for sequence in schedule}), 3)
        self.assertTrue(all(sorted(sequence) == sorted(args.policies) for sequence in schedule))
        self.assertTrue(all(call.args[2] == (100, 100) for call in trial.call_args_list
                            if call.args[1]['policy'] == 'equal-weight'))

    def test_phase_a_stops_the_schedule_for_unconfirmed_cleanup(self):
        output = self.path / 'run'
        args = SimpleNamespace(repeats=3, policies=('balanced', 'equal-weight'), seed=24,
                               output=output, experiment='share')
        config = {'condition': 'contended', 'gcc': 'gcc'}

        def residue(_workspace, record, _weights):
            set_metrics(record, {'agent_cpu_percent': 50})
            record['cleanup_errors'] = ['scope cgroup still exists']

        with (patch('benchmark.exclusive_session', return_value=nullcontext({})),
              patch('benchmark.metadata', return_value=config),
              patch('benchmark.presets', return_value={'balanced': (100, 100)}),
              patch('benchmark.prepare', side_effect=lambda directory, _config: directory.mkdir()),
              patch('benchmark.phase_a_trial', side_effect=residue) as trial):
            self.assertEqual(phase_a(args), 1)
        trial.assert_called_once()
        [result] = output.glob('*/trial.json')
        record = json.loads(result.read_text())
        self.assertEqual(record['status'], 'partial')
        self.assertTrue(record['metric_states']['agent_cpu_percent']['comparable'])

    def test_phase_b_uses_weighted_slices_when_scope_has_no_cpu_controller(self):
        units = {}
        for name, path, parent in (
            ('arg.slice', '/arg.slice', '-.slice'),
            ('arg-agent.slice', '/arg.slice/arg-agent.slice', 'arg.slice'),
            ('agent.scope', '/arg.slice/arg-agent.slice/agent.scope', 'arg-agent.slice'),
            ('arg-app.slice', '/arg.slice/arg-app.slice', 'arg.slice'),
            ('app.scope', '/arg.slice/arg-app.slice/app.scope', 'arg-app.slice'),
        ):
            directory = self.path / path.lstrip('/')
            directory.mkdir()
            (directory / 'cgroup.procs').write_text('')
            if name.endswith('.slice'):
                (directory / 'cpu.weight').write_text('100')
                (directory / 'cpu.max').write_text('max 100000')
            else:
                (directory / 'cgroup.events').write_text('populated 1\n')
            units[name] = {'Id': name, 'ControlGroup': path, 'Slice': parent, 'Transient': 'yes',
                           'Description': f'ARG uid-{os.getuid()} {name}', 'InvocationID': '1' * 32}
        with (patch('evidence.CGROUP', self.path), patch('evidence.unit', side_effect=units.__getitem__),
              patch('evidence.scope_members', side_effect=lambda _path, _cpu, pids: pids),
              patch('evidence.process', side_effect=lambda pid: {'pid': pid, 'start_ticks': 1, 'cgroup': '/test'})):
            pair = inspect_pair(('agent.scope', 'app.scope'), (1, 2), (1, 2), 0, managed=True)
        self.assertIsNone(pair['agent']['scope_settings']['weight'])
        self.assertEqual(pair['agent']['group_settings']['weight'], 100)
        check_pair(pair, pair, (100, 100))
        with self.assertRaisesRegex(RuntimeError, 'expected workload .scope'):
            inspect_pair(('arg-agent.slice', 'app.scope'), (1, 2), (1, 2), 0, managed=True)

    def test_scope_membership_and_affinity_are_required(self):
        pid = os.getpid()
        with (patch('evidence.members', return_value=[pid]),
              patch('evidence.cgroup_path', return_value='/scope/nested') as cgroup,
              patch('evidence.os.sched_getaffinity', return_value={2}) as affinity):
            self.assertEqual(scope_members('/scope', 2, [pid]), [pid])
            affinity.return_value = {2, 3}
            with self.assertRaisesRegex(RuntimeError, 'has affinity'):
                scope_members('/scope', 2, [pid])
            cgroup.return_value = '/scope-other'
            with self.assertRaisesRegex(RuntimeError, 'outside /scope'):
                scope_members('/scope', 2, [pid])

    def test_late_scope_read_is_rejected_in_phase_b(self):
        config = {'seconds': 1}
        groups = {role: {'scope': {'ControlGroup': f'/{role}.scope'}, 'group': {'ControlGroup': f'/{role}.slice'}}
                  for role in ('agent', 'app')}
        record = new_record('B', 'share', 'balanced', 1, 'contended', config, {})
        record['first'] = groups
        on_time = {'read_before_ns': SECOND, 'read_after_ns': SECOND + 500}
        late = {'read_before_ns': SECOND, 'read_after_ns': SECOND + 200_000_000}
        with (patch('benchmark.CGROUP', self.path), patch('benchmark.sleep_until'),
              patch('benchmark.counters', side_effect=[on_time.copy() for _ in range(3)] + [late])):
            with self.assertRaisesRegex(RuntimeError, 'window tolerance'):
                snapshot(record, 'cpu_end', SECOND)

    def test_chrome_skips_dispatch_if_preparation_misses_slot(self):
        class CDP:
            def evaluate(self, _expression, **_kwargs):
                return {'x': 1, 'y': 2}

        sample = {'sample_id': 1}
        with patch('chrome_probe.time.monotonic_ns', return_value=100):
            click(CDP(), sample, 100)
        self.assertEqual(sample['status'], 'missing')
        self.assertNotIn('dispatch_start_ns', sample)

    def test_chrome_latency_uses_page_times_and_keeps_late_ack_missing(self):
        class CDP:
            def evaluate(self, expression, **_kwargs):
                if expression.startswith('window.arm'):
                    return {'x': 1, 'y': 2}
                return {'id': 1, 'event_ms': 90.0, 'callback_ms': 115.0}

            def call(self, *_args, **_kwargs):
                return None

        for acknowledged, status in ((99, 'ok'), (100, 'missing')):
            sample = {'sample_id': 1}
            with patch('chrome_probe.time.monotonic_ns', side_effect=[10, 11, 12, 13, 14, acknowledged]):
                click(CDP(), sample, 100)
            self.assertEqual(sample['status'], status)
            self.assertEqual(sample['acknowledged_ns'], acknowledged)
            self.assertEqual(sample.get('latency_ms'), 25.0 if status == 'ok' else None)

    def test_capture_keeps_wrapper_identity_and_checks_spin_child(self):
        config = {'cpu': min(os.sched_getaffinity(0)), 'seconds': 1, 'agent': 'spin', 'app': 'idle'}
        record = {'config': config, 'parent_unit': 'trial.slice'}
        for role, pid in [('agent', 101), ('app', 202)]:
            write_json(self.path / f'{role}-ready.json', {'pid': pid})
        write_json(self.path / 'agent-spin-pid.json', {'pid': 303})
        evidence = {'parent': '/sys/fs/cgroup/trial.slice',
                    'agent': {'scope': {'ControlGroup': '/agent'}, 'members': [101, 303]},
                    'app': {'scope': {'ControlGroup': '/app'}, 'members': [202]}}
        with (patch('benchmark.inspect_pair', return_value=evidence) as inspect,
              patch('benchmark.scope_members', side_effect=lambda _path, _cpu, pids: sorted(pids)) as membership,
              patch('benchmark.check_pair'), patch('benchmark.snapshot'), patch('benchmark.cpu_metrics'),
              patch('benchmark.collect_metrics'), patch('benchmark.arm', return_value={'start_ns': 1, 'end_ns': 2})):
            measure(self.path, record, ('agent.scope', 'app.scope'), (100, 100))
        self.assertEqual([call.args[2] for call in inspect.call_args_list], [(101, 202), (101, 202)])
        self.assertEqual(membership.call_args_list[0].args[2], [101, 303])

    def test_failed_chrome_start_records_expected_and_missing(self):
        config = {'cpu': 2, 'seconds': 3, 'interval_s': 0.8}
        record = new_record('A', 'responsive', 'balanced', 1, 'contended', config, {})
        with record_trial(self.path, record):
            raise RuntimeError('fixture Chrome startup error')
        metrics = json.loads((self.path / 'trial.json').read_text())['metrics']
        self.assertEqual((metrics['app_expected'], metrics['app_samples'], metrics['app_missing']), (3, 0, 3))

    def test_weight_and_quota_failures(self):
        info = {'group': {}, 'scope': {}, 'group_inode': 1, 'scope_inode': 2,
                'group_settings': {'weight': 100}, 'scope_settings': {'cpu_max': {}},
                'pids': [{'pid': 1, 'start_ticks': 10, 'cgroup': '/test'}]}
        pair = {'agent': info, 'app': info}
        check_pair(pair, pair, [100, 100])
        with self.assertRaisesRegex(RuntimeError, 'unexpected kernel CPUWeight'):
            check_pair(pair, pair, [400, 100])
        info['scope_settings']['cpu_max']['ancestor'] = '50000 100000'
        with self.assertRaisesRegex(RuntimeError, 'CPU quota limited'):
            check_pair(pair, pair, [100, 100])


class IndependentReviewTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name)

    def record(self, workspace, experiment, policy, **config):
        workspace.mkdir(exist_ok=True)
        record = new_record('B', experiment, policy, 1, 'contended', config, {})
        record['provenance'] = {'benchmark_git_sha': 'same-head', 'content_sha256': 'fixture-hash'}
        return record

    def responses(self, workspace, window, good, delay):
        rows = []
        for index in range(37):
            planned = window['start_ns'] + index * 800_000_000
            row = {'sample_id': planned - window['warmup_ns'], 'phase': 'measurement',
                   'status': 'missing', 'planned_ns': planned}
            if index < good:
                row.update(status='ok', latency_ms=delay)
            rows.append(json.dumps(row))
        (workspace / 'app-responses.jsonl').write_text('\n'.join(rows) + '\n')

    def run_responsive_fixture(self, workspace, *, app_weight=100, delay=0, p95=150, samples=37,
                               app_stops_early=False, environment_changed=False, gcc_error=False, late_error=False,
                               escape_at=None):
        record = self.record(workspace, 'responsive', 'balanced', agent='compile', app='chrome',
                             cpu=min(os.sched_getaffinity(0)), seconds=30, interval_s=0.8, delay_ms=delay)
        record.update(phase='A', parent_unit='trial.slice')
        window = {'warmup_ns': 0, 'start_ns': SECOND, 'end_ns': 31 * SECOND}
        self.responses(workspace, window, samples, p95)
        job_path = workspace / 'agent-jobs.jsonl'
        good_job = json.dumps({'start_ns': 2 * SECOND, 'end_ns': 3 * SECOND, 'status': 'ok'}) + '\n'
        job_path.write_text(good_job if not gcc_error else 'truncated')
        first = {'parent': '/sys/fs/cgroup/trial.slice'}
        for role, pid in ('agent', 101), ('app', 202):
            write_json(workspace / f'{role}-ready.json', {'pid': pid, 'launcher_pid': pid + 1})
            early = role == 'app' and app_stops_early
            write_json(workspace / f'{role}-done.json',
                       {'status': 'failed' if early else 'ok', 'monotonic_ns': 30_800_000_000 if early else 36 * SECOND})
            group = {'ControlGroup': f'/trial.slice/{role}.scope'}
            first[role] = {'group': group, 'scope': group, 'group_inode': pid, 'scope_inode': pid,
                           'pids': [{'pid': pid, 'start_ticks': 10, 'cgroup': group['ControlGroup']}],
                           'members': [pid], 'group_settings': {'weight': 100},
                           'scope_settings': {'cpu_max': {'group': 'max 100000'}}}
        last = deepcopy(first)
        last['app']['group_settings']['weight'] = app_weight
        probe = SimpleNamespace(poll=lambda: 0, wait=lambda **kwargs: 0)
        browser = {'pid': 202, 'cgroup': '/trial.slice/app.scope'}
        tree_checks = 0

        def observe_tree(_ready):
            nonlocal tree_checks
            tree_checks += 1
            child = {'pid': 204, 'cgroup': '/foreign.scope' if tree_checks == escape_at else browser['cgroup']}
            return [browser, child]

        with (patch('benchmark.inspect_pair', side_effect=[first, last]),
              patch('benchmark.unit', return_value=first['app']['scope']), patch('benchmark.reattach_chrome'),
              patch('benchmark.chrome_tree', side_effect=observe_tree),
              patch('benchmark.scope_members', side_effect=lambda _path, _cpu, pids: sorted(pids)),
              patch('benchmark.snapshot'), patch('benchmark.cpu_metrics', return_value={'agent_cpu_percent': 50}),
              patch('benchmark.subprocess.Popen', return_value=probe),
              patch('benchmark.await_probe_ready', return_value={'completed_ns': 1, 'published_ns': 2,
                                                                 'accepted_ns': 3, 'deadline_ns': 4}),
              patch('benchmark.await_file', side_effect=lambda path, *args: path),
              patch('benchmark.arm', return_value=window),
              patch('benchmark.check_prepared', side_effect=RuntimeError('benchmark input changed')
                    if environment_changed else None)):
            with record_trial(workspace, record):
                measure(workspace, record, ('agent.scope', 'app.scope'), (100, 100), descriptions=('a', 'b'))
                self.assertNotIn('app_positive_control_pass', record['metrics'])
                if late_error:
                    raise RuntimeError('independent failure after collection')
        return json.loads((workspace / 'trial.json').read_text())

    def test_chrome_scope_loss_excludes_policy_metrics(self):
        for boundary, observed_at in [('measurement', 3), ('end', 32)]:
            with self.subTest(boundary=boundary):
                record = self.run_responsive_fixture(self.path / boundary, delay=150, escape_at=observed_at)
                self.assertEqual(record['status'], 'failed')
                self.assertEqual(record['measurement_checks']['end']['status'], 'failed')
                self.assertEqual(record['chrome_membership'][boundary]['status'], 'failed')
                self.assertIn('/foreign.scope', record['error'])
                self.assertEqual(record['metrics']['app_positive_control_pass'], 0)
                self.assertEqual(record['metrics']['app_p95_ms'], 150)
                for metric in ('app_p95_ms', 'agent_jobs_per_s'):
                    self.assertFalse(record['metric_states'][metric]['comparable'])

    def test_end_weight_mismatch_excludes_recovered_metrics_and_preserves_their_values(self):
        changed = self.run_responsive_fixture(self.path / 'changed', app_weight=400)
        matched = self.run_responsive_fixture(self.path / 'matched')
        self.assertEqual(changed['status'], 'failed')
        self.assertEqual(changed['first']['app']['group_settings']['weight'], 100)
        self.assertEqual(changed['last']['app']['group_settings']['weight'], 400)
        self.assertEqual(changed['measurement_checks']['start']['status'], 'passed')
        self.assertIn('CPUWeight changed from 100 to 400', changed['measurement_checks']['end']['reason'])
        for field in ('app_p95_ms', 'agent_jobs_per_s'):
            self.assertEqual(changed['metrics'][field], matched['metrics'][field])
            self.assertTrue(changed['metric_states'][field]['valid'])
            self.assertFalse(changed['metric_states'][field]['comparable'])
            self.assertTrue(matched['metric_states'][field]['comparable'])
        export = self.path / 'csv'
        summarize([self.path], export)
        with (export / 'summary.csv').open() as stream:
            rows = {row['metric']: row for row in csv.DictReader(stream)}
        for field in ('app_p95_ms', 'agent_jobs_per_s'):
            self.assertEqual((rows[field]['n'], rows[field]['n_failed'], rows[field]['excluded']), ('1', '0', '1'))
            self.assertIn('CPUWeight changed from 100 to 400', rows[field]['exclusion_reasons'])

    def test_positive_control_waits_for_final_validation(self):
        cases = (
            ('pass', {'p95': 120}, 1, None),
            ('early-app', {'app_stops_early': True}, 0, 'app workload stopped'),
            ('wrong-policy', {'app_weight': 400}, 0, 'end measurement conditions'),
            ('changed-environment', {'environment_changed': True}, 0, 'benchmark input changed'),
            ('low-p95', {'p95': 119.9}, 0, '120 ms'),
            ('missing-sample', {'samples': 36}, 0, '37 scheduled'),
        )
        for name, options, expected, reason in cases:
            with self.subTest(name=name):
                record = self.run_responsive_fixture(self.path / name, delay=150, **options)
                self.assertEqual(record['metrics']['app_positive_control_pass'], expected)
                if reason:
                    self.assertIn(reason, record['metric_states']['app_positive_control_pass']['reason'])
                else:
                    self.assertEqual(record['status'], 'ok')
                    self.assertTrue(record['metric_states']['app_p95_ms']['comparable'])
                if name == 'early-app':
                    self.assertEqual((record['status'], record['metrics']['app_p95_ms']), ('partial', 150))
                    self.assertFalse(record['metric_states']['app_p95_ms']['comparable'])

    def test_independent_gcc_failure_preserves_verified_chrome_comparison(self):
        record = self.run_responsive_fixture(self.path / 'gcc-error', delay=150, gcc_error=True)
        self.assertEqual(record['status'], 'partial')
        self.assertTrue(record['metric_states']['app_p95_ms']['comparable'])
        self.assertFalse(record['metric_states']['agent_jobs_per_s']['comparable'])
        self.assertEqual(record['metrics']['app_positive_control_pass'], 0)
        self.assertIn('trial status partial', record['metric_states']['app_positive_control_pass']['reason'])
        failed = self.run_responsive_fixture(self.path / 'late-error', delay=150, late_error=True)
        self.assertEqual(failed['status'], 'failed')
        self.assertTrue(failed['metric_states']['app_p95_ms']['comparable'])
        self.assertTrue(failed['metric_states']['agent_jobs_per_s']['comparable'])
        self.assertEqual(failed['metrics']['app_positive_control_pass'], 0)

    def test_reexport_does_not_publish_success_for_a_damaged_positive_control(self):
        workspace = self.path / 'control'
        record = self.run_responsive_fixture(workspace, delay=150)
        self.assertEqual(record['metrics']['app_positive_control_pass'], 1)
        raw = workspace / 'app-responses.jsonl'
        data = raw.read_bytes()
        raw.write_bytes(data + data.splitlines(keepends=True)[0])
        export = self.path / 'csv'
        summarize([workspace], export)
        with (export / 'trials.csv').open() as stream:
            self.assertEqual(next(csv.DictReader(stream))['app_positive_control_pass'], '0')
        self.assertEqual(json.loads((workspace / 'trial.json').read_text())['metrics']['app_positive_control_pass'], 1)

    def test_share_requires_sustained_contest_and_idle_does_not(self):
        window = {'start_ns': SECOND, 'end_ns': 2 * SECOND}
        for experiment, app_bins, expected in (
            ('share', [0, 0, 0, 0, 0], False),
            ('share', [1, 1, 0, 1, 1], False),
            ('share', [1, 1, 1, 1, 1], True),
            ('idle', [], None),
        ):
            workspace = self.path / f'{experiment}-{expected}-{sum(app_bins)}'
            record = self.record(workspace, experiment, 'app', agent='spin',
                                 app='spin' if experiment == 'share' else 'idle')
            set_metrics(record, {'agent_usage_usec': 1_000_000, 'app_usage_usec': 500_000 if any(app_bins) else 0,
                                 'agent_theory_share_percent': 20, 'app_theory_share_percent': 80})
            for role, bins in [('agent', [1] * 5), ('app', app_bins)]:
                write_json(workspace / f'{role}-done.json', {'status': 'ok', 'monotonic_ns': window['end_ns']})
                if bins:
                    write_json(workspace / f'{role}-spin.json',
                               {**window, 'first_ns': SECOND - 1, 'last_ns': 2 * SECOND + 1,
                                'sampled_start_ns': SECOND, 'sampled_end_ns': 2 * SECOND,
                                'cpu_ns': 500_000_000 if any(bins) else 0, 'bins': bins, 'batches': sum(bins),
                                'iterations_per_batch': 32768})
            collect_metrics(workspace, record, window, None)
            if expected is None:
                self.assertNotIn('contention', record)
                self.assertTrue(record['metric_states']['agent_worker_cpu_percent']['comparable'])
            else:
                self.assertEqual(record['contention']['verified'], expected)
                self.assertEqual(record['metric_states']['agent_theory_share_percent']['comparable'], expected)

    def test_missing_chrome_responses_cannot_become_a_latency_improvement(self):
        window = {'warmup_ns': 0, 'start_ns': SECOND, 'end_ns': 31 * SECOND}
        for policy, good, delay in [('app', 1, 5), ('balanced', 37, 20)]:
            workspace = self.path / policy
            record = self.record(workspace, 'responsive', policy, seconds=30, interval_s=0.8, delay_ms=0)
            record['window'] = window
            self.responses(workspace, window, good, delay)
            collect_chrome(workspace, record)
            self.assertEqual(record['metrics']['app_p95_ms'], delay)
            self.assertEqual(record['metrics']['app_missing_rate'], (37 - good) / 37)
            write_json(workspace / 'trial.json', record)
        export = self.path / 'csv'
        summarize([self.path], export)
        with (export / 'summary.csv').open() as stream:
            rows = {row['policy']: row for row in csv.DictReader(stream) if row['metric'] == 'app_p95_ms'}
        self.assertEqual((rows['app']['n'], rows['app']['mean']), ('0', ''))
        self.assertIn('99%', rows['app']['exclusion_reasons'])
        self.assertEqual((rows['balanced']['n'], rows['balanced']['mean']), ('1', '20'))

    def test_gcc_failure_before_or_after_window_only_affects_dependent_metrics(self):
        window = {'warmup_ns': 0, 'start_ns': SECOND, 'end_ns': 31 * SECOND}
        for after in (True, False):
            workspace = self.path / str(after)
            record = self.record(workspace, 'responsive', 'app', agent='compile', app='chrome',
                                 seconds=30, interval_s=0.8, delay_ms=0)
            record['window'] = window
            set_metrics(record, {'agent_cpu_percent': 20, 'controller_rss_mean_mib': 5})
            self.responses(workspace, window, 37, 20)
            failure = window['end_ns'] + (SECOND if after else -SECOND)
            jobs = [{'start_ns': 2 * SECOND, 'end_ns': 3 * SECOND, 'status': 'ok'},
                    {'start_ns': failure - 2 * SECOND, 'end_ns': failure, 'status': 'failed'}]
            (workspace / 'agent-jobs.jsonl').write_text('\n'.join(map(json.dumps, jobs)) + '\n')
            write_json(workspace / 'agent-done.json', {'status': 'failed', 'monotonic_ns': failure, 'error': 'GCC fixture'})
            write_json(workspace / 'app-done.json', {'status': 'ok', 'monotonic_ns': window['end_ns']})
            collect_metrics(workspace, record, window, SimpleNamespace(wait=lambda **kwargs: 0))
            self.assertEqual(record['status'], 'partial')
            for name in ('agent_cpu_percent', 'app_p95_ms', 'agent_jobs_per_s', 'controller_rss_mean_mib'):
                self.assertEqual(record['metric_states'][name]['comparable'], after, name)
            self.assertEqual(record['incidents'][0]['phase'], 'after-window' if after else 'measurement')

    def test_gcc_completion_time_survives_absent_or_truncated_job_log(self):
        window = {'warmup_ns': 0, 'start_ns': SECOND, 'end_ns': 31 * SECOND}
        for index, (stopped, log, comparable) in enumerate((
            (15 * SECOND, None, False),
            (15 * SECOND, '{"start_ns":', False),
            (32 * SECOND, 'normal', True),
            (32 * SECOND, '{"start_ns":', True),
            ('invalid timestamp', None, False),
        )):
            with self.subTest(stopped=stopped, log=log):
                workspace = self.path / str(index)
                record = self.record(workspace, 'responsive', 'app', agent='compile', app='chrome',
                                     seconds=30, interval_s=0.8, delay_ms=0)
                record['window'] = window
                self.responses(workspace, window, 37, 20)
                set_metrics(record, {'agent_cpu_percent': 50})
                write_json(workspace / 'agent-done.json',
                           {'status': 'failed', 'error': 'GCC failed', 'monotonic_ns': stopped})
                write_json(workspace / 'app-done.json', {'status': 'ok', 'monotonic_ns': 36 * SECOND})
                jobs = workspace / 'agent-jobs.jsonl'
                if log == 'normal':
                    jobs.write_text(json.dumps({'start_ns': 2 * SECOND, 'end_ns': 3 * SECOND, 'status': 'ok'}) + '\n')
                elif log:
                    jobs.write_text(log)
                saved = jobs.read_bytes() if jobs.exists() else None

                collect_metrics(workspace, record, window, SimpleNamespace(wait=lambda **kwargs: 0))

                self.assertEqual(record['metrics']['app_p95_ms'], 20)
                self.assertEqual(record['metrics']['agent_cpu_percent'], 50)
                for metric in ('app_p95_ms', 'agent_cpu_percent'):
                    self.assertEqual(record['metric_states'][metric]['comparable'], comparable)
                self.assertEqual(record['metric_states']['agent_jobs_per_s']['comparable'], log == 'normal')
                self.assertEqual(jobs.read_bytes() if jobs.exists() else None, saved)
                if isinstance(stopped, str):
                    self.assertIn('coverage unverified', record['metric_states']['app_p95_ms']['reason'])

    def test_worker_completion_at_measurement_boundary(self):
        window = {'warmup_ns': 0, 'start_ns': SECOND, 'end_ns': 31 * SECOND}
        early = 30_800_000_000
        for role in ('agent', 'app'):
            for index, (status, when, last_alive, comparable) in enumerate((
                ('failed', early, None, False),
                ('ok', early, None, False),
                ('ok', window['end_ns'], None, True),
                ('ok', 36 * SECOND, None, True),
                ('failed', 32 * SECOND, None, True),
                ('failed', 31_010_000_000, 30_990_000_000, False),
            )):
                with self.subTest(role=role, status=status, when=when, last_alive=last_alive):
                    workspace = self.path / f'{role}-{index}'
                    record = self.record(workspace, 'responsive', 'app', agent='compile', app='chrome',
                                         seconds=30, interval_s=0.8, delay_ms=0)
                    record['window'] = window
                    set_metrics(record, {'agent_cpu_percent': 50, 'app_cpu_percent': 25})
                    self.responses(workspace, window, 37, 20)
                    (workspace / 'agent-jobs.jsonl').write_text(
                        json.dumps({'start_ns': 2 * SECOND, 'end_ns': 3 * SECOND, 'status': 'ok'}) + '\n')
                    for worker in ('agent', 'app'):
                        done = {'status': 'ok', 'monotonic_ns': 36 * SECOND}
                        if worker == role:
                            done.update(status=status, monotonic_ns=when)
                            if last_alive is not None:
                                done['last_alive_ns'] = last_alive
                        write_json(workspace / f'{worker}-done.json', done)

                    collect_metrics(workspace, record, window, SimpleNamespace(wait=lambda **kwargs: 0))

                    for metric in ('agent_cpu_percent', 'app_cpu_percent', 'agent_jobs_per_s', 'app_p95_ms'):
                        self.assertTrue(record['metric_states'][metric]['valid'])
                        self.assertEqual(record['metric_states'][metric]['comparable'], comparable, metric)
                    self.assertEqual(record['metrics']['app_p95_ms'], 20)

    def test_export_revalidates_chrome_slot_ids_and_coverage(self):
        window = {'warmup_ns': 0, 'start_ns': SECOND, 'end_ns': 31 * SECOND}
        for policy in ('balanced', 'duplicated', 'bad-slot', 'wrong-id', 'removed'):
            workspace = self.path / policy
            record = self.record(workspace, 'responsive', policy, seconds=30, interval_s=0.8, delay_ms=0)
            record['window'] = window
            self.responses(workspace, window, 37, 20)
            collect_chrome(workspace, record)
            write_json(workspace / 'trial.json', record)
            source = workspace / 'app-responses.jsonl'
            original = source.read_text().splitlines()
            if policy == 'duplicated':
                original.append(original[0])
            elif policy in ('bad-slot', 'wrong-id'):
                first = json.loads(original[0])
                if policy == 'bad-slot':
                    first.update(planned_ns=window['end_ns'], sample_id=window['end_ns'])
                else:
                    first['sample_id'] = 5
                original[0] = json.dumps(first)
            elif policy == 'removed':
                original.pop()
            source.write_text('\n'.join(original) + '\n')
        saved = (self.path / 'duplicated' / 'app-responses.jsonl').read_bytes()

        export = self.path / 'csv'
        summarize([self.path], export)

        with (export / 'summary.csv').open() as stream:
            rows = {row['policy']: row for row in csv.DictReader(stream) if row['metric'] == 'app_p95_ms'}
        self.assertEqual((rows['balanced']['n'], rows['balanced']['mean']), ('1', '20'))
        for policy in ('duplicated', 'bad-slot', 'wrong-id', 'removed'):
            self.assertEqual((rows[policy]['n'], rows[policy]['mean']), ('0', ''))
        with (export / 'responses.csv').open() as stream:
            self.assertEqual(sum(row['policy'] == 'duplicated' for row in csv.DictReader(stream)), 37)
        with (export / 'data_errors.csv').open() as stream:
            errors = list(csv.DictReader(stream))
        self.assertTrue(any(row['line'] == '38' and 'duplicate Chrome' in row['reason'] for row in errors))
        self.assertTrue(any(row['line'] == '1' and 'outside scheduled' in row['reason'] for row in errors))
        self.assertTrue(any(row['line'] == '1' and 'ID does not match' in row['reason'] for row in errors))
        self.assertTrue(any('disagree with recorded metrics' in row['reason'] for row in errors))
        self.assertEqual((self.path / 'duplicated' / 'app-responses.jsonl').read_bytes(), saved)

    def test_pressed_at_deadline_aborts_browser_without_releasing_or_next_slot(self):
        write_json(self.path / 'config.json', {'interval_s': 0.5})
        write_json(self.path / 'window.json', {'warmup_ns': 0, 'start_ns': 0, 'end_ns': SECOND * 2})
        clock = [0]
        events = []
        armed = []

        class CDP:
            def evaluate(self, expression, **kwargs):
                if expression.startswith('window.arm'):
                    armed.append(expression)
                    return {'x': 1, 'y': 2}
                return True

            def call(self, method, **kwargs):
                if method == 'Input.dispatchMouseEvent':
                    events.append(kwargs['type'])
                    clock[0] = kwargs['deadline']

            def close(self):
                pass

        with (patch('chrome_probe.prepare_probe', return_value=CDP()), patch('chrome_probe.sleep_until'),
              patch('chrome_probe.time.monotonic_ns', side_effect=lambda: clock[0])):
            with self.assertRaisesRegex(RuntimeError, 'mousePressed'):
                collect(self.path, PROBE_READY_SECONDS * SECOND)
        self.assertEqual(events, ['mousePressed'])
        self.assertEqual(len(armed), 1)
        self.assertTrue((self.path / 'chrome-input-abort.json').exists())
        rows = [json.loads(line) for line in (self.path / 'app-responses.jsonl').read_text().splitlines()]
        self.assertEqual([row['status'] for row in rows], ['failed', 'missing', 'missing', 'missing'])

    def test_damaged_utf8_jsonl_trial_and_wrong_shapes_preserve_other_exports(self):
        good = self.path / 'good'
        bad = self.path / 'bad'
        corrupt = self.path / 'invalid-trial'
        wrong_shape = self.path / 'wrong-shape'
        for workspace in (good, bad, corrupt, wrong_shape):
            record = self.record(workspace, 'share', 'balanced', seconds=30)
            set_metrics(record, {'agent_cpu_percent': 50})
            write_json(workspace / 'trial.json', record)
        inputs = {
            bad / 'app-responses.jsonl': b'{"sample_id":0,"planned_ns":1,"phase":"measurement","status":"missing"}\n'
                                          b'\xff\n{"truncated":\n',
            bad / 'agent-jobs.jsonl': b'[]\n',
            corrupt / 'trial.json': b'{"schema":',
            wrong_shape / 'trial.json': b'{"schema":2,"phase":[]}',
        }
        for path, data in inputs.items():
            path.write_bytes(data)
        export = self.path / 'csv'
        summarize([self.path], export)
        with (export / 'data_errors.csv').open() as stream:
            errors = list(csv.DictReader(stream))
        self.assertEqual(len(errors), 5)
        self.assertTrue(any(row['type'] == 'UnicodeDecodeError' and row['line'] == '2' for row in errors))
        with (export / 'trials.csv').open() as stream:
            self.assertTrue(any(Path(row['trial']).name == 'good' and row['status'] == 'ok'
                                for row in csv.DictReader(stream)))
        for path, data in inputs.items():
            self.assertEqual(path.read_bytes(), data)

    def test_same_head_different_content_or_settings_never_pool(self):
        for index, (identity, seconds) in enumerate([('hash-a', 30), ('hash-b', 30), ('hash-a', 31)]):
            workspace = self.path / str(index)
            record = self.record(workspace, 'share', 'balanced', seconds=seconds)
            record['provenance']['content_sha256'] = identity
            set_metrics(record, {'agent_cpu_percent': 50 + index})
            write_json(workspace / 'trial.json', record)
        export = self.path / 'csv'
        summarize([self.path], export)
        with (export / 'summary.csv').open() as stream:
            groups = list(csv.DictReader(stream))
        self.assertEqual(len(groups), 3)
        self.assertEqual({row['n'] for row in groups}, {'1'})
        self.assertEqual({row['benchmark_git_sha'] for row in groups}, {'same-head'})
        actual = provenance()
        self.assertIn('tests/benchmark/spin.c', actual['files_sha256'])
        self.assertIn('tests/benchmark/benchmark.py', actual['files_sha256'])

    def test_changed_prepared_workload_is_rejected(self):
        workspace = self.path / 'prepared'
        identity = provenance()
        prepare(workspace, {'source_revision': identity['benchmark_git_sha'], 'gcc': 'gcc',
                            'cpu': 2, 'agent': 'compile', 'app': 'idle'})
        self.assertEqual(check_prepared(workspace)['content_sha256'], identity['content_sha256'])
        (workspace / 'compile-input.c').write_text('/* changed */')
        with self.assertRaisesRegex(RuntimeError, 'prepared workload or settings changed'):
            check_prepared(workspace)

    def test_ordinary_condition_launches_direct_children_without_new_scopes(self):
        output = self.path / 'ordinary'
        args = SimpleNamespace(phase='B', experiment='share', repeat=1, output=output, product_revision='a' * 40)
        config = {'condition': 'contended', 'agent': 'spin', 'app': 'spin'}
        child = SimpleNamespace(poll=lambda: 0)
        with (patch('benchmark.exclusive_session', return_value=nullcontext({})),
              patch('benchmark.metadata', return_value=config), patch('benchmark.check_prepared', return_value={}),
              patch('benchmark.prepare', side_effect=lambda directory, _config: directory.mkdir()),
              patch('benchmark.process', return_value={'cgroup': '/ordinary-session.scope'}),
              patch('benchmark.subprocess.Popen', return_value=child) as popen,
              patch('benchmark.await_file'), patch('benchmark.measure') as measure):
            self.assertEqual(ordinary(args), 0)
        self.assertEqual([call.args[0] for call in popen.call_args_list],
                         [[str(output / 'agent-launch')], [str(output / 'app-launch')]])
        self.assertEqual(measure.call_args.args[2:], (None, None))
        trial = json.loads((output / 'trial.json').read_text())
        self.assertEqual((trial['phase'], trial['policy'], trial['controller_mode']), ('B', 'ordinary', 'absent'))

    def test_controller_cpu_endpoints_survive_missing_intermediate_rss_sample(self):
        record = new_record('B', 'share', 'app', 1, 'contended', {}, {})
        record['controller_errors'] = ['one intermediate sample unavailable']
        record['controller'] = [{'monotonic_ns': index * SECOND, 'deadline_ns': index * SECOND,
                                 'in_window': True, 'cpu_ticks': index * 10, 'ticks_per_second': 100,
                                 'rss_bytes': 1024} for index in (1, 3)]
        collect_controller(record, {'start_ns': SECOND, 'end_ns': 3 * SECOND})
        self.assertTrue(record['metric_states']['controller_cpu_percent']['comparable'])
        self.assertFalse(record['metric_states']['controller_rss_mean_mib']['comparable'])


class ChromeReadinessTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name)
        self.url = Path(__file__).resolve().with_name('app.html').as_uri() + '?delay=150.0'
        self.config = {'delay_ms': 150.0}
        self.now = 0
        self.deadline = 250_000_000
        self.cdp = Mock()
        self.cdp.evaluate.return_value = self.state()
        self.enterContext(patch('chrome_probe.time.monotonic_ns', side_effect=lambda: self.now))
        self.enterContext(patch('chrome_probe.sleep_until', side_effect=self.advance))
        self.enterContext(patch('benchmark.sleep_until', side_effect=self.advance))

    def advance(self, instant):
        self.now = instant

    def state(self, **updates):
        return {'url': self.url, 'ready_state': 'complete', 'visibility_state': 'visible',
                'hidden': False, 'arm_type': 'function', 'button_exists': True,
                'button_visible': True, 'load_end_ms': 80, **updates}

    def report(self):
        return json.loads((self.path / 'probe-readiness.json').read_text())

    def prepare_page(self):
        with patch('chrome_probe.connect', return_value=self.cdp) as connection:
            result = prepare_probe(self.path, self.config, self.deadline)
        connection.assert_called_once_with(self.path, self.url, self.deadline, self.report())
        return result

    def assert_ready(self, polls):
        self.assertIs(self.prepare_page(), self.cdp)
        self.assertEqual(self.cdp.evaluate.call_count, polls)
        for call in self.cdp.evaluate.call_args_list:
            self.assertEqual(call.kwargs['deadline'], self.deadline)
        self.cdp.call.assert_called_once_with('Page.bringToFront', deadline=self.deadline)
        self.assertEqual(self.report()['status'], 'ready')
        self.assertTrue((self.path / 'probe-ready.json').is_file())
        self.assertFalse((self.path / 'window.json').exists())

    def assert_initialization_failure(self, reason):
        with patch('chrome_probe.connect', return_value=self.cdp):
            with self.assertRaisesRegex(RuntimeError, reason):
                prepare_probe(self.path, self.config, self.deadline)
        self.cdp.close.assert_called_once()
        self.assertEqual(self.report()['status'], 'failed')
        self.assertRegex(self.report()['reason'], reason)
        self.assertFalse((self.path / 'probe-ready.json').exists())

    def test_ready_immediately(self):
        self.assert_ready(1)

    def test_waits_for_navigation_and_javascript(self):
        self.cdp.evaluate.side_effect = [
            self.state(url='about:blank', ready_state='loading', arm_type='undefined',
                       button_exists=False, button_visible=False),
            self.state(ready_state='interactive', arm_type='undefined'),
            self.state(),
        ]
        self.assert_ready(3)

    def test_waits_for_hidden_page_to_become_visible(self):
        self.cdp.evaluate.side_effect = [self.state(hidden=True, visibility_state='hidden'), self.state()]
        self.assert_ready(2)

    def test_javascript_timeout_records_last_state(self):
        self.cdp.evaluate.return_value = self.state(arm_type='undefined')
        self.assert_initialization_failure('window.arm is undefined')
        self.assertEqual(self.report()['page']['arm_type'], 'undefined')
        self.assertEqual(self.now, self.deadline)

    def test_hidden_timeout_records_last_state(self):
        self.cdp.evaluate.return_value = self.state(hidden=True, visibility_state='hidden')
        self.assert_initialization_failure('page is hidden')
        self.assertIs(self.report()['page']['hidden'], True)
        self.assertEqual(self.report()['page']['visibility_state'], 'hidden')

    def test_wrong_document_fails_without_readiness_marker(self):
        self.cdp.evaluate.return_value = self.state(url='file:///tmp/wrong.html')
        self.assert_initialization_failure('unexpected benchmark document URL')
        self.assertEqual(self.report()['page']['url'], 'file:///tmp/wrong.html')

    def test_connection_close_preserves_previous_button_observation(self):
        self.cdp.evaluate.side_effect = [
            self.state(button_visible=False),
            ConnectionError('DevTools closed the connection'),
        ]
        self.assert_initialization_failure('DevTools closed the connection')
        self.assertFalse(self.report()['page']['button_visible'])
        self.assertIn('button #action is not displayed', self.report()['reason'])

    def test_ready_response_at_deadline_cannot_publish_marker(self):
        def late_response(*_args, **_kwargs):
            self.now = self.deadline
            return self.state()

        self.cdp.evaluate.side_effect = late_response
        self.assert_initialization_failure('CDP deadline expired')

    def test_readiness_is_published_and_accepted_within_same_deadline(self):
        self.now = 100_000_000
        self.assert_ready(1)
        self.now = 150_000_000
        timing = await_probe_ready(self.path, self.deadline, Mock())
        self.assertEqual(timing, {'completed_ns': 100_000_000, 'published_ns': 100_000_000, 'accepted_ns': 150_000_000,
                                  'deadline_ns': self.deadline})

    def test_staging_after_final_page_check_cannot_publish(self):
        def slow_write(path, data):
            write_json(path, data)
            if path.name == 'probe-ready.pending.json':
                self.advance(self.deadline + 20_000_000)

        with patch('chrome_probe.write_json', side_effect=slow_write):
            self.assert_initialization_failure('was not published before the deadline')
        self.assertEqual(self.report()['page']['arm_type'], 'function')

    def test_publication_completing_at_twenty_seconds_plus_twenty_ms_is_rejected(self):
        self.deadline = 20 * SECOND
        self.now = self.deadline - 10_000_000
        replace = Path.replace

        def late_rename(source, target):
            if target.name == 'probe-ready.json':
                self.advance(20_020_000_000)
            return replace(source, target)

        with patch.object(Path, 'replace', autospec=True, side_effect=late_rename):
            self.assert_initialization_failure('publication completed after the deadline')

    def test_observation_at_twenty_seconds_plus_thirty_ms_is_rejected(self):
        self.deadline = 20 * SECOND
        self.now = self.deadline - 10_000_000
        marker = self.path / 'probe-ready.json'
        write_json(marker, {'status': 'ok', 'completed_ns': self.now})
        read_text = Path.read_text

        def late_read(path):
            self.advance(20_030_000_000)
            return read_text(path)

        with patch.object(Path, 'read_text', autospec=True, side_effect=late_read):
            with self.assertRaisesRegex(TimeoutError, 'not accepted before the deadline'):
                await_probe_ready(self.path, self.deadline, Mock())

    def test_existing_marker_after_deadline_is_rejected(self):
        write_json(self.path / 'probe-ready.json', {'status': 'ok', 'completed_ns': 100_000_000})
        self.now = self.deadline + 1
        with self.assertRaisesRegex(TimeoutError, 'not accepted before the deadline'):
            await_probe_ready(self.path, self.deadline, Mock())

    def test_marker_cannot_claim_future_completion(self):
        write_json(self.path / 'probe-ready.json', {'status': 'ok', 'completed_ns': self.deadline + 1})
        write_json(self.path / 'probe-readiness.json', {'status': 'ready', 'completed_ns': self.deadline + 1,
                                                       'published_ns': self.deadline + 1})
        with self.assertRaisesRegex(RuntimeError, 'invalid probe completion or publication timestamp'):
            await_probe_ready(self.path, self.deadline, Mock())

    def test_marker_without_final_probe_diagnosis_cannot_be_accepted(self):
        write_json(self.path / 'probe-ready.json', {'status': 'ok', 'completed_ns': 0})
        write_json(self.path / 'probe-readiness.json', {'status': 'waiting', 'reason': 'last observation'})
        probe = Mock()
        probe.poll.return_value = None
        with self.assertRaisesRegex(TimeoutError, 'not accepted before the deadline'):
            await_probe_ready(self.path, self.deadline, probe)
        self.assertEqual(self.now, self.deadline)

    def test_waits_for_complete_devtools_active_port(self):
        profile = self.path / 'chrome-profile'
        profile.mkdir()
        active = profile / 'DevToolsActivePort'
        active.touch()
        target = {'type': 'page', 'url': self.url,
                  'webSocketDebuggerUrl': 'ws://127.0.0.1:12345/devtools/page/target'}

        def finish_writing(instant):
            self.advance(instant)
            active.write_text('12345\n/devtools/browser/instance')

        with (patch('chrome_probe.sleep_until', side_effect=finish_writing),
              patch('chrome_probe.list_targets', return_value=[target]) as targets,
              patch('chrome_probe.DevTools', return_value=self.cdp) as connection):
            self.assertIs(connect(self.path, self.url, self.deadline, {}), self.cdp)
        targets.assert_called_once_with(12345, self.deadline)
        connection.assert_called_once_with(12345, '/devtools/page/target', self.deadline)

    def test_http_response_cannot_keep_extending_shared_deadline(self):
        def slow_byte(_size):
            self.now += 100_000_000
            return b'x'

        sock = Mock()
        sock.recv.side_effect = slow_byte
        with patch('chrome_probe.socket.create_connection', return_value=sock):
            with self.assertRaisesRegex(TimeoutError, 'CDP deadline expired'):
                open_http(12345, b'GET /json/list HTTP/1.1\r\n\r\n', self.deadline)
        sock.close.assert_called_once()
        self.assertEqual(sock.recv.call_count, 3)

    def test_collector_reports_probe_failure_before_arming(self):
        config = {'cpu': min(os.sched_getaffinity(0)), 'agent': 'compile', 'app': 'chrome'}
        record = new_record('A', 'responsive', 'balanced', 1, 'contended', config, {})
        for role, pid in [('agent', 101), ('app', 202)]:
            write_json(self.path / f'{role}-ready.json', {'pid': pid})
        observation = {'status': 'waiting', 'stage': 'document readiness', 'reason': 'page is hidden',
                       'page': self.state(hidden=True, visibility_state='hidden')}
        write_json(self.path / 'probe-readiness.json', observation)
        probe = Mock()
        probe.poll.return_value = None

        def on_exit(**_kwargs):
            write_json(self.path / 'probe-readiness.json', {**observation, 'final_probe_write': True})

        probe.wait.side_effect = on_exit
        with (patch('benchmark.subprocess.Popen', return_value=probe) as start,
              patch('benchmark.arm') as arm):
            with self.assertRaisesRegex(RuntimeError, 'before the deadline: page is hidden'):
                measure(self.path, record, (), (100, 100))
        self.assertEqual(start.call_args.args[0][-2:], ['--ready-deadline-ns', str(PROBE_READY_SECONDS * SECOND)])
        result = record['probe_readiness']
        self.assertEqual(self.report(), result)
        self.assertEqual(result['status'], 'failed')
        self.assertEqual(result['last_reason'], 'page is hidden')
        self.assertEqual(result['stage'], observation['stage'])
        self.assertEqual(result['page'], observation['page'])
        self.assertTrue(result['final_probe_write'])
        self.assertTrue(result['collector_timed_out'])
        arm.assert_not_called()
        probe.terminate.assert_called_once()


class ChromeScopeTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name)
        self.app = '/user/bench.slice/benchapp.scope'
        self.desktop = '/user/app.slice/app-com.google.Chrome-202.scope'
        self.ready = {'launcher_pid': 201, 'pid': 202, 'chrome_start_ticks': 7}
        self.browser = {'pid': 202, 'ppid': 201, 'start_ticks': 7, 'cgroup': self.app, 'affinity': [2]}
        self.renderer = {'pid': 203, 'ppid': 202, 'start_ticks': 8, 'cgroup': self.app, 'affinity': [2]}
        self.destination = {'Id': 'benchapp.scope', 'Transient': 'yes', 'Description': 'test app',
                            'ControlGroup': self.app, 'Slice': 'bench.slice', 'InvocationID': 'a' * 32}
        self.source = {'Id': Path(self.desktop).name, 'Transient': 'yes', 'ControlGroup': self.desktop,
                       'Slice': 'app.slice', 'InvocationID': 'b' * 32}

    def test_browser_and_renderer_must_both_be_in_scope(self):
        record = {'config': {'cpu': 2}}
        with (patch('benchmark.chrome_tree', return_value=[self.browser, self.renderer]),
              patch('benchmark.scope_members', return_value=[201, 202, 203]) as scoped):
            verify_chrome(record, self.ready, self.app, 'before-window', ordinary=False)
        scoped.assert_called_once_with(self.app, 2, [201, 202, 203])
        self.assertEqual(record['chrome_membership']['before-window']['status'], 'passed')

    def test_browser_is_not_identified_by_launcher_or_reused_pid(self):
        with patch('evidence.chrome_process', return_value={**self.browser, 'start_ticks': 9}):
            with self.assertRaisesRegex(RuntimeError, 'main PID, parent or start time'):
                chrome_tree(self.ready)

    def test_verified_isolated_browser_is_reattached_before_scope_check(self):
        profile = self.path / 'chrome-profile'
        profile.mkdir()
        (profile / 'SingletonLock').symlink_to('host-202')
        browser = {**self.browser, 'cgroup': self.desktop}
        observation = {}
        with (patch('evidence.chrome_tree', side_effect=[[browser, self.renderer], [browser, self.renderer],
                                                        [self.browser, self.renderer]]),
              patch('evidence.cgroup_path', return_value=self.app),
              patch('evidence.unit', side_effect={self.source['Id']: self.source, 'benchapp.scope': self.destination}.get),
              patch('evidence.members', return_value=[202]),
              patch('evidence.restore_chrome_affinity', side_effect=[[], [206]]) as pin,
              patch('evidence.subprocess.run', return_value=SimpleNamespace(returncode=0, stderr='')) as bus):
            reattach_chrome(self.path, self.ready, self.destination, 'test app', 'bench.slice', 2, observation)
        self.assertEqual(observation['moved'], [202])
        self.assertEqual(observation['affinity_restored_tids'], [206])
        self.assertEqual([call.args for call in pin.call_args_list],
                         [(self.browser, self.app, 2), (self.renderer, self.app, 2)])
        self.assertEqual(bus.call_args.args[0][-6:], ['AttachProcessesToUnit', 'ssau', 'benchapp.scope', '', '1', '202'])

    def test_reattachment_rejects_unverified_process_in_desktop_scope(self):
        profile = self.path / 'chrome-profile'
        profile.mkdir()
        (profile / 'SingletonLock').symlink_to('host-202')
        with (patch('evidence.chrome_tree', return_value=[{**self.browser, 'cgroup': self.desktop}, self.renderer]),
              patch('evidence.cgroup_path', return_value=self.app),
              patch('evidence.unit', side_effect={self.source['Id']: self.source, 'benchapp.scope': self.destination}.get),
              patch('evidence.members', return_value=[202, 700]), patch('evidence.subprocess.run') as bus):
            with self.assertRaisesRegex(RuntimeError, 'unverified process'):
                reattach_chrome(self.path, self.ready, self.destination, 'test app', 'bench.slice', 2, {})
        bus.assert_not_called()

    def test_reattached_thread_affinity_is_restored_for_verified_process(self):
        thread = self.path / '206'
        thread.mkdir()
        with (patch('evidence.chrome_process', return_value=self.browser),
              patch('evidence.Path.iterdir', return_value=[thread]),
              patch('evidence.os.sched_getaffinity', side_effect=[{0, 1, 2}, {2}]),
              patch('evidence.os.sched_setaffinity') as set_mask):
            self.assertEqual(restore_chrome_affinity(self.browser, self.app, 2), [206])
        set_mask.assert_called_once_with(206, {2})
        with (patch('evidence.chrome_process', return_value={**self.browser, 'cgroup': self.desktop}),
              patch('evidence.os.sched_setaffinity') as set_mask):
            with self.assertRaisesRegex(RuntimeError, 'destination changed'):
                restore_chrome_affinity(self.browser, self.app, 2)
        set_mask.assert_not_called()

    def test_launcher_in_app_scope_cannot_hide_browser_or_child_outside(self):
        for index in (0, 1):
            with self.subTest(index=index):
                tree = deepcopy([self.browser, self.renderer])
                tree[index]['cgroup'] = self.desktop
                record = {'config': {'cpu': 2}}
                with patch('benchmark.chrome_tree', return_value=tree):
                    with self.assertRaisesRegex(RuntimeError, f'Chrome PID {202 + index} is in .*outside'):
                        verify_chrome(record, self.ready, self.app, 'before-window', ordinary=False)
                self.assertEqual(record['chrome_membership']['before-window']['status'], 'failed')

    def test_scope_failure_prevents_window_and_cleans_up_own_scopes_and_browser(self):
        config = {'cpu': min(os.sched_getaffinity(0)), 'agent': 'compile', 'app': 'chrome'}
        trial = new_record('A', 'responsive', 'balanced', 1, 'contended', config, {})
        write_json(self.path / 'app-ready.json', self.ready)
        write_json(self.path / 'agent-ready.json', {'pid': 101})
        agent, app, probe = Mock(pid=101), Mock(pid=201), Mock()
        probe.poll.return_value = None
        parent = 'argbenchid.slice'
        pair = {'parent': f'/cgroup/{parent}'}

        def unit_for(name):
            role = 'app' if name.endswith('app.scope') else 'agent'
            return {**self.destination, 'Id': name, 'Description': f'ARG benchmark argbenchid {role}',
                    'Slice': parent, 'ControlGroup': self.app}

        def snapshot_for(path):
            return {**unit_for(path.name), 'ControlGroup': str(path)}

        close_fd = os.close

        with (patch('benchmark.uuid.uuid4', return_value=SimpleNamespace(hex='id')),
              patch('benchmark.subprocess.Popen', side_effect=[agent, app, probe]) as launch,
              patch('benchmark.start_trial_slice'), patch('benchmark.cleanup_snapshot', side_effect=snapshot_for),
              patch('benchmark.os.pidfd_open', side_effect=[91, 92]),
              patch('benchmark.os.close', side_effect=lambda fd: close_fd(fd) if fd not in (91, 92) else None) as close,
              patch('benchmark.signal.pidfd_send_signal') as send,
              patch('benchmark.await_probe_ready'), patch('benchmark.unit', side_effect=unit_for),
              patch('benchmark.reattach_chrome'), patch('benchmark.inspect_pair', return_value=pair),
              patch('benchmark.check_pair'), patch('benchmark.arm') as arm,
              patch('benchmark.chrome_tree', return_value=[{**self.browser, 'cgroup': self.desktop}]),
              patch('benchmark.await_phase_a_cleanup') as wait_cleanup,
              patch('benchmark.systemctl', return_value='/manager')):
            with self.assertRaisesRegex(RuntimeError, 'Chrome PID 202 is in .*outside'):
                phase_a_trial(self.path, trial, (100, 100))
        self.assertNotIn('--property=Delegate=yes', launch.call_args_list[0].args[0])
        self.assertIn('--property=Delegate=yes', launch.call_args_list[1].args[0])
        arm.assert_not_called()
        probe.terminate.assert_called_once()
        self.assertEqual([call.args for call in send.call_args_list], [(91, signal.SIGTERM), (92, signal.SIGTERM)])
        self.assertEqual([call.args for call in close.call_args_list if call.args[0] in (91, 92)], [(91,), (92,)])
        units, tracked, launchers, _deadline = wait_cleanup.call_args.args
        self.assertTrue(set(trial['scopes'] + [parent, trial['setup_unit']]) <= {path.name for path in units})
        self.assertEqual(tracked, {(202, 7)})
        self.assertEqual(launchers, [agent, app])
        self.assertNotIn('cleanup_errors', trial)


class CleanupTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.workspace = Path(temporary.name)
        self.manager = Path('/manager')
        self.name = 'argbenchtokenapp.scope'
        self.cgroup = self.manager / 'argbenchtoken.slice' / self.name
        self.owned = {'Id': self.name, 'Description': 'ARG benchmark argbenchtoken app',
                      'Slice': 'argbenchtoken.slice', 'Transient': 'yes', 'InvocationID': 'a' * 32,
                      'ActiveState': 'active', 'ControlGroup': str(self.cgroup), 'LoadState': 'loaded',
                      'FragmentPath': ''}
        self.unloaded = {**self.owned, 'InvocationID': '', 'ControlGroup': '', 'LoadState': 'not-found',
                         'ActiveState': 'inactive', 'Transient': 'no'}
        self.owned['cgroup_inode'] = 17
        self.now = 0.0
        self.enterContext(patch('benchmark.time.monotonic', side_effect=lambda: self.now))
        self.enterContext(patch('benchmark.time.sleep', side_effect=self.advance))

    def advance(self, amount):
        self.now += amount

    def show(self, state):
        return '\n'.join(f'{key}={value}' for key, value in state.items())

    def wait(self, tracked=None, children=()):
        await_phase_a_cleanup({self.cgroup: self.owned}, set() if tracked is None else tracked, children, 0.15)

    def slice_state(self):
        path = self.cgroup.parent
        prior = {**self.owned, 'Id': path.name, 'Description': path.name, 'Slice': '-.slice',
                 'ControlGroup': str(path)}
        inactive = {**prior, 'Description': f'Slice /{path.stem}', 'Transient': 'no',
                    'ActiveState': 'inactive', 'InvocationID': '', 'ControlGroup': ''}
        return path, prior, inactive

    def test_automatic_unload_is_success_when_cgroup_is_gone(self):
        child = Mock(pid=201, **{'poll.return_value': 0})
        with (patch('benchmark.systemctl', return_value=self.show(self.unloaded)) as ctl,
              patch('benchmark.cgroup_inode', return_value=None)):
            self.wait(children=[child])
        child.poll.assert_called_once_with()
        self.assertTrue(all(call.args[0] == 'show' for call in ctl.call_args_list))

    def test_auto_unload_during_cleanup_tracks_and_rechecks_the_member(self):
        tracked = set()
        with (patch('benchmark.systemctl', side_effect=[self.show(self.owned), self.show(self.unloaded)]) as ctl,
              patch('benchmark.members', return_value=[201]), patch('benchmark.cgroup_inode', side_effect=[17, None]),
              patch('benchmark.live_start_ticks', side_effect=[37, 37, None])):
            self.wait(tracked)
        self.assertEqual(tracked, {(201, 37)})
        self.assertEqual([call.args[0] for call in ctl.call_args_list], ['show', 'show'])
        self.assertGreater(self.now, 0)

    def test_unloaded_unit_does_not_excuse_a_remaining_cgroup(self):
        with (patch('benchmark.systemctl', return_value=self.show(self.unloaded)),
              patch('benchmark.members', return_value=[]), patch('benchmark.cgroup_inode', return_value=17)):
            with self.assertRaisesRegex(RuntimeError, 'cleanup timed out after 10s: .*cgroup remains'):
                self.wait()
        self.assertEqual(self.now, 0.15)

    def test_replacement_and_ownership_mismatch_are_not_stopped(self):
        for replacement in ({**self.owned, 'InvocationID': 'b' * 32},
                            {**self.owned, 'Description': 'another scope'},
                            {**self.owned, 'Id': 'different.scope'}):
            self.now = 0
            with (self.subTest(replacement=replacement),
                  patch('benchmark.systemctl', side_effect=[self.show(self.owned), self.show(replacement)]) as ctl,
                  patch('benchmark.cgroup_inode', return_value=17), patch('benchmark.members', return_value=[])):
                with self.assertRaisesRegex(RuntimeError, 'ownership or InvocationID|exact unit'):
                    self.wait()
                self.assertEqual([call.args[0] for call in ctl.call_args_list], ['show', 'show'])

    def test_replacement_immediately_after_query_cannot_receive_stop(self):
        current = self.owned

        def query(*args, **_kwargs):
            nonlocal current
            self.assertEqual(args[0], 'show')
            result = self.show(current)
            current = {**self.owned, 'InvocationID': 'b' * 32}
            return result

        with (patch('benchmark.systemctl', side_effect=query) as ctl,
              patch('benchmark.cgroup_inode', return_value=17), patch('benchmark.members', return_value=[]),
              patch('benchmark.signal.pidfd_send_signal') as send):
            record = {'config': {'app': 'spin'}}
            errors = finish_phase_a(self.workspace, record, self.manager, {self.cgroup: self.owned}, [], [], True)
        self.assertIn('ownership or InvocationID', errors[0])
        self.assertEqual(ctl.call_count, 2)
        send.assert_not_called()

    def test_query_error_during_unload_reconciliation_fails(self):
        with (patch('benchmark.systemctl', side_effect=[self.show(self.owned), RuntimeError('Failed to connect to bus')]),
              patch('benchmark.members', side_effect=FileNotFoundError), patch('benchmark.cgroup_inode', return_value=17)):
            with self.assertRaisesRegex(RuntimeError, 'Failed to connect to bus'):
                self.wait()

    def test_cleanup_query_failure_is_reported(self):
        with patch('benchmark.systemctl', side_effect=RuntimeError('access denied')):
            with self.assertRaisesRegex(RuntimeError, 'access denied'):
                self.wait()

    def test_inactive_implicit_slice_definition_has_no_running_invocation(self):
        path, prior, inactive = self.slice_state()
        with (patch('benchmark.systemctl', return_value=self.show(inactive)) as ctl,
              patch('benchmark.cgroup_inode', return_value=None)):
            self.assertIsNone(pending_unit(path, prior, set(), 0.15))
            self.assertTrue(all(call.args[0] == 'show' for call in ctl.call_args_list))
        with patch('benchmark.systemctl', return_value=self.show({**inactive, 'FragmentPath': '/other.slice'})):
            with self.assertRaisesRegex(RuntimeError, 'ownership or InvocationID'):
                pending_unit(path, prior, set(), 0.15)

    def test_parent_removed_after_pid_list_is_confirmed(self):
        path, prior, inactive = self.slice_state()
        tracked = set()
        with (patch('benchmark.systemctl', side_effect=[self.show(prior), self.show(inactive)]) as ctl,
              patch('benchmark.members', return_value=[201]), patch('benchmark.Path.iterdir', side_effect=FileNotFoundError),
              patch('benchmark.live_start_ticks', return_value=37),
              patch('benchmark.cgroup_inode', side_effect=[17, None])):
            self.assertIsNone(pending_unit(path, prior, tracked, 0.15))
        self.assertEqual(tracked, {(201, 37)})
        self.assertEqual(ctl.call_count, 2)

    def test_parent_removed_during_child_iteration_is_confirmed(self):
        path, prior, inactive = self.slice_state()

        def removed_during_iteration(_path):
            yield self.workspace
            raise FileNotFoundError(path)

        with (patch('benchmark.systemctl', side_effect=[self.show(prior), self.show(inactive)]),
              patch('benchmark.members', return_value=[]),
              patch('benchmark.Path.iterdir', autospec=True, side_effect=removed_during_iteration),
              patch('benchmark.cgroup_inode', side_effect=[17, None])):
            self.assertIsNone(pending_unit(path, prior, set(), 0.15))

    def test_parent_directory_recreated_during_scan_is_rejected(self):
        path, prior, inactive = self.slice_state()
        with (patch('benchmark.systemctl', side_effect=[self.show(prior), self.show(inactive)]),
              patch('benchmark.members', return_value=[]), patch('benchmark.Path.iterdir', side_effect=FileNotFoundError),
              patch('benchmark.cgroup_inode', side_effect=[17, 18])):
            with self.assertRaisesRegex(RuntimeError, 'replacement cgroup'):
                pending_unit(path, prior, set(), 0.15)

    def test_parent_auto_removal_does_not_hide_a_live_child_scope(self):
        path, prior, inactive = self.slice_state()

        def query(*args, **_kwargs):
            return self.show(inactive if args[-1] == path.name else self.owned)

        with (patch('benchmark.systemctl', side_effect=query),
              patch('benchmark.cgroup_inode', side_effect=lambda group: None if group.name == path.name else 17),
              patch('benchmark.members', return_value=[])):
            with self.assertRaisesRegex(RuntimeError, f'{self.name} cgroup remains'):
                await_phase_a_cleanup({path: prior, self.cgroup: self.owned}, set(), [], 0.15)

    def test_same_original_pid_is_residue_but_reuse_is_not(self):
        with patch('benchmark.live_start_ticks', return_value=37):
            with self.assertRaisesRegex(RuntimeError, r'still running: \[201\]'):
                await_phase_a_cleanup({}, {(201, 37)}, [], 0.15)
        self.now = 0
        with patch('benchmark.live_start_ticks', return_value=38):
            await_phase_a_cleanup({}, {(201, 37)}, [], 0.15)
        with patch('benchmark.live_start_ticks', side_effect=PermissionError('unreadable PID')):
            with self.assertRaisesRegex(PermissionError, 'unreadable PID'):
                await_phase_a_cleanup({}, {(201, 37)}, [], 0.15)

    def test_external_chrome_scope_is_verified_and_never_stopped(self):
        name = 'app-com.google.Chrome-201.scope'
        path = self.manager / 'app.slice' / name
        source = {**self.owned, 'Id': name, 'Slice': 'app.slice', 'ControlGroup': str(path)}
        record = {'chrome_reentry': {'source_scope': source}}
        units, tracked = chrome_cleanup_resources(self.workspace, record, self.manager)
        with (patch('benchmark.systemctl', return_value=self.show(source)) as ctl,
              patch('benchmark.cgroup_inode', return_value=17), patch('benchmark.members', return_value=[])):
            with self.assertRaisesRegex(RuntimeError, 'cgroup remains'):
                await_phase_a_cleanup(units, tracked, [], 0.15)
        self.assertTrue(all(call.args[0] == 'show' for call in ctl.call_args_list))

    def test_timeout_names_original_launcher_and_signal_is_not_escalated(self):
        child = Mock(pid=91, **{'poll.return_value': None})
        record = {'config': {'app': 'idle'}}
        with patch('benchmark.signal.pidfd_send_signal') as send:
            errors = finish_phase_a(self.workspace, record, self.manager, {}, [child], [19], False)
        send.assert_called_once_with(19, signal.SIGTERM)
        self.assertIn('cleanup timed out after 10s: launcher PID 91 has not exited', errors)

    def test_early_chrome_failure_remains_failed_after_read_only_portal_cleanup(self):
        portal = self.manager / 'app.slice/app-com.google.Chrome-201.scope'
        active = {**self.owned, 'Id': portal.name, 'ControlGroup': str(portal), 'Slice': 'app.slice'}
        gone = {**self.unloaded, 'Id': portal.name}
        config = {'app': 'chrome', 'seconds': 30, 'interval_s': 0.8, 'delay_ms': 150.0}
        record = new_record('A', 'responsive', 'balanced', 1, 'contended', config, {})
        ready = {'pid': 201, 'launcher_pid': 190, 'chrome_start_ticks': 37}
        write_json(self.workspace / 'app-ready.json', ready)
        tree = [{'pid': 201, 'start_ticks': 37, 'cgroup': str(portal)},
                {'pid': 202, 'start_ticks': 38, 'cgroup': str(portal)}]

        def query(*args, **_kwargs):
            self.assertEqual(args[0], 'show')
            state = active if args[-1] == portal.name and self.now < 0.10 else {**gone, 'Id': args[-1]}
            return self.show(state)

        def live(pid):
            return {201: 37, 202: 38}[pid] if self.now < 0.20 else None

        with (patch('benchmark.systemctl', side_effect=query), patch('benchmark.chrome_tree', return_value=tree) as observe,
              patch('benchmark.cgroup_inode', side_effect=lambda path: 17 if path.name == portal.name and self.now < 0.10 else None),
              patch('benchmark.members', return_value=[201, 202]), patch('benchmark.live_start_ticks', side_effect=live),
              patch('benchmark.signal.pidfd_send_signal') as send):
            with record_trial(self.workspace, record):
                try:
                    raise RuntimeError('injected Chrome initialization failure')
                finally:
                    self.assertEqual(finish_phase_a(self.workspace, record, self.manager, {}, [], [19], False), [])
        observe.assert_called_once_with(ready)
        send.assert_called_once_with(19, signal.SIGTERM)
        self.assertGreaterEqual(self.now, 0.20)
        self.assertEqual(record['status'], 'failed')
        self.assertEqual(record['error'], 'injected Chrome initialization failure')
        self.assertEqual(record['metrics']['app_positive_control_pass'], 0)

    def test_unverified_portal_residue_waits_without_adopting_members(self):
        path = self.manager / 'app.slice/app-com.google.Chrome-201.scope'
        state = {**self.owned, 'Id': path.name, 'ControlGroup': str(path), 'Slice': 'app.slice'}
        with (patch('benchmark.systemctl', return_value=self.show(state)) as ctl,
              patch('benchmark.cgroup_inode', return_value=17), patch('benchmark.members', return_value=[777]),
              patch('benchmark.live_start_ticks') as read_pid):
            with self.assertRaisesRegex(RuntimeError, 'cleanup timed out after 10s: .*cgroup remains'):
                await_phase_a_cleanup({path: None}, set(), [], 0.15)
        self.assertEqual(self.now, 0.15)
        read_pid.assert_not_called()
        self.assertTrue(all(call.args[0] == 'show' for call in ctl.call_args_list))

    def test_unverified_unit_replacement_and_wrong_cgroup_fail_read_only(self):
        for change, reason in (({'InvocationID': 'b' * 32}, 'replacement InvocationID'),
                               ({'ControlGroup': '/another/path'}, 'unexpected unit or cgroup')):
            self.now = 0
            with (self.subTest(change=change),
                  patch('benchmark.systemctl', side_effect=[self.show(self.owned), self.show({**self.owned, **change})]) as ctl,
                  patch('benchmark.cgroup_inode', return_value=17), patch('benchmark.members', return_value=[])):
                with self.assertRaisesRegex(RuntimeError, reason):
                    await_phase_a_cleanup({self.cgroup: None}, set(), [], 0.15)
            self.assertEqual([call.args[0] for call in ctl.call_args_list], ['show', 'show'])

    def test_setup_handoff_failure_releases_and_waits_for_unsnapshotted_resources(self):
        config = {'app': 'idle'}
        record = new_record('A', 'idle', 'balanced', 1, 'app-idle', config, {})

        def start(workspace, _service, _parent):
            (workspace / 'slice-ready').write_text(f'301 41 {"a" * 32}\n')
            raise RuntimeError('injected setup readiness handoff failure')

        def query(*args, **_kwargs):
            if args == ('show', '--property=ControlGroup', '--value'):
                return str(self.manager)
            self.assertTrue((self.workspace / 'slice-release').exists())
            self.assertEqual(args[0], 'show')
            name = args[-1]
            parent = self.manager / record['parent_unit']
            path = parent if name == parent.name else self.manager / 'app.slice' / name
            if self.now >= 0.10:
                return self.show({**self.unloaded, 'Id': name})
            return self.show({**self.owned, 'Id': name, 'ControlGroup': str(path),
                             'Slice': '-.slice' if path == parent else 'app.slice'})

        with (patch('benchmark.start_trial_slice', side_effect=start), patch('benchmark.systemctl', side_effect=query),
              patch('benchmark.cgroup_inode', side_effect=lambda _path: 17 if self.now < 0.10 else None),
              patch('benchmark.members', return_value=[]), patch('benchmark.Path.iterdir', return_value=iter(())),
              patch('benchmark.live_start_ticks', side_effect=lambda pid: 41 if pid == 301 and self.now < 0.15 else None),
              patch('benchmark.signal.pidfd_send_signal') as send):
            with record_trial(self.workspace, record):
                phase_a_trial(self.workspace, record, (100, 100))
        self.assertEqual(record['status'], 'failed')
        self.assertEqual(record['error'], 'injected setup readiness handoff failure')
        self.assertNotIn('cleanup_errors', record)
        self.assertGreaterEqual(self.now, 0.15)
        send.assert_not_called()

    def test_setup_ready_identity_rejects_replacement_or_original_pid_residue(self):
        path = self.manager / 'app.slice/checkedsetup.service'
        (self.workspace / 'slice-ready').write_text(f'301 41 {"a" * 32}\n')
        record = {'setup_unit': path.name, 'config': {'app': 'idle'}}
        different = {**self.owned, 'Id': path.name, 'Slice': 'app.slice', 'ControlGroup': str(path),
                     'InvocationID': 'b' * 32}
        with (patch('benchmark.systemctl', return_value=self.show(different)), patch('benchmark.cgroup_inode', return_value=17)):
            errors = finish_phase_a(self.workspace, record, self.manager, {path: None}, [], [], False)
        self.assertIn('replacement InvocationID', errors[0])
        with (patch('benchmark.systemctl', return_value=self.show({**self.unloaded, 'Id': path.name})),
              patch('benchmark.cgroup_inode', return_value=None), patch('benchmark.live_start_ticks', return_value=41)):
            errors = finish_phase_a(self.workspace, record, self.manager, {path: None}, [], [], False)
        self.assertEqual(self.now, 10)
        self.assertIn('original processes still running: [301]', errors[0])

    def test_pidfd_open_emfile_preserves_start_failure_and_pending_launcher(self):
        record = new_record('A', 'idle', 'balanced', 1, 'app-idle', {'app': 'idle'}, {})
        child = Mock(pid=91, **{'poll.return_value': None})

        def query(*args, **_kwargs):
            if args == ('show', '--property=ControlGroup', '--value'):
                return str(self.manager)
            name = args[-1]
            if name in record['scopes']:
                parent = record['parent_unit']
                return self.show({**self.owned, 'Id': name, 'Slice': parent,
                                  'ControlGroup': str(self.manager / parent / name)})
            return self.show({**self.unloaded, 'Id': name})

        with (patch('benchmark.start_trial_slice'), patch('benchmark.cleanup_snapshot', return_value={}),
              patch('benchmark.subprocess.Popen', return_value=child), patch('benchmark.systemctl', side_effect=query),
              patch('benchmark.os.pidfd_open', side_effect=OSError(errno.EMFILE, 'injected fd limit')),
              patch('benchmark.cgroup_inode', side_effect=lambda path: 17 if path.name.endswith('.scope') else None),
              patch('benchmark.members', return_value=[91]), patch('benchmark.signal.pidfd_send_signal') as send):
            with record_trial(self.workspace, record):
                phase_a_trial(self.workspace, record, (100, 100))
        self.assertEqual(record['status'], 'failed')
        self.assertIn('injected fd limit', record['error'])
        self.assertIn('launcher PID 91 has not exited', record['cleanup_errors'][0])
        self.assertIn('cgroup remains', record['cleanup_errors'][0])
        self.assertEqual(self.now, 10)
        send.assert_not_called()
        child.terminate.assert_not_called()
        child.kill.assert_not_called()

    def test_signal_permission_failure_keeps_polling_without_fallback_signal(self):
        child = Mock(pid=91, **{'poll.side_effect': lambda: None if self.now < 0.10 else 0})
        record = {'config': {'app': 'idle'}}
        with patch('benchmark.signal.pidfd_send_signal', side_effect=PermissionError('injected signal denial')) as send:
            errors = finish_phase_a(self.workspace, record, self.manager, {}, [child], [19], False)
        send.assert_called_once_with(19, signal.SIGTERM)
        self.assertEqual(errors, ['injected signal denial'])
        self.assertGreaterEqual(self.now, 0.10)
        child.terminate.assert_not_called()
        child.kill.assert_not_called()

    def test_schedule_continues_after_confirmed_automatic_parent_removal(self):
        path, prior, inactive = self.slice_state()
        output = self.workspace / 'run'
        args = SimpleNamespace(repeats=2, policies=('balanced',), seed=24, output=output, experiment='share')

        def finish(_workspace, _record, _weights):
            with (patch('benchmark.systemctl', side_effect=[self.show(prior), self.show(inactive)]),
                  patch('benchmark.members', return_value=[]),
                  patch('benchmark.Path.iterdir', side_effect=FileNotFoundError),
                  patch('benchmark.cgroup_inode', side_effect=[17, None])):
                await_phase_a_cleanup({path: prior}, set(), [], 0.15)

        with (patch('benchmark.exclusive_session', return_value=nullcontext({})),
              patch('benchmark.metadata', return_value={'condition': 'contended', 'gcc': 'gcc'}),
              patch('benchmark.presets', return_value={'balanced': (100, 100)}),
              patch('benchmark.prepare', side_effect=lambda directory, _config: directory.mkdir()),
              patch('benchmark.phase_a_trial', side_effect=finish) as trial):
            self.assertEqual(phase_a(args), 0)
        self.assertEqual(trial.call_count, 2)


class WorkloadTest(unittest.TestCase):
    def test_prepare_product_policy_probe_and_limited_spin_smoke(self):
        with tempfile.TemporaryDirectory() as temporary:
            workspace = Path(temporary) / 'case name'
            cpu = min(os.sched_getaffinity(0))
            config = {'gcc': 'gcc', 'cpu': cpu, 'agent': 'spin', 'app': 'idle'}
            prepare(workspace, config)
            self.assertEqual(presets(workspace, 'gcc'), {'balanced': (100, 100), 'app': (100, 400), 'agent': (400, 100)})
            with self.assertRaises(FileExistsError):
                prepare(workspace, config)
            with subprocess.Popen([str(workspace / 'agent-launch')]) as child:
                try:
                    deadline = time.monotonic() + 3
                    while not (workspace / 'agent-ready.json').exists():
                        self.assertLess(time.monotonic(), deadline)
                        time.sleep(0.01)
                    start = time.monotonic_ns() + 200_000_000
                    write_json(workspace / 'window.json', {'warmup_ns': start - 100_000_000,
                                                           'start_ns': start, 'end_ns': start + 50_000_000,
                                                           'stop_ns': start + 100_000_000})
                    self.assertEqual(child.wait(timeout=4), 0)
                finally:
                    if child.poll() is None:
                        child.terminate()
            self.assertGreater(json.loads((workspace / 'agent-spin.json').read_text())['batches'], 0)


if __name__ == '__main__':
    unittest.main()
