"""Phase B contracts independent of a user's ARG session and X11 window."""
import argparse
import json
from pathlib import Path
import tempfile
import time
import unittest
from unittest.mock import patch

import phase_b as b
import phase_b_agent as agent
import phase_b_host as host
from phase_b_input import ChromeWindow, PageState, X11, page_sample


class MetricsTest(unittest.TestCase):
    def test_total_capacity_divides_by_cpu_count(self):
        sample = lambda usage, ns: dict(inode=12, cpu_stat={'usage_usec': usage},
                                      read_before_ns=ns, read_after_ns=ns)
        for n in (1, 2, 4):
            item = b.normalized(sample(30, 0), sample(30 + 500_000 * n, 1_000_000_000), n)
            self.assertEqual(item['one_cpu_percent'], 50 * n)
            self.assertEqual(item['capacity_percent'], 50)

    def test_counter_replacement_and_backwards_clock_fail(self):
        start = dict(inode=1, cpu_stat={'usage_usec': 20}, read_before_ns=4, read_after_ns=4)
        for finish in ({**start, 'inode': 3}, {**start, 'read_before_ns': 0},
                       {**start, 'cpu_stat': {'usage_usec': 10}}):
            with self.assertRaisesRegex(RuntimeError, 'counter'):
                b.normalized(start, finish, 2)

    def test_combined_threshold_not_per_group(self):
        capacity = {'agent': [42] * 5, 'app': [44] * 5}
        progress = {role: [True] * 5 for role in capacity}
        pressure = {role: [10] * 5 for role in capacity}
        self.assertTrue(b.contention('responsive', capacity, progress, pressure))
        progress['app'][2] = False
        self.assertFalse(b.contention('responsive', capacity, progress, pressure))
        progress['app'][2] = True
        pressure['app'][1:] = [0] * 4
        self.assertFalse(b.contention('responsive', capacity, progress, pressure))

    def test_solo_threshold_requires_four_bins(self):
        self.assertTrue(b.contention('agent-only', {'agent': [90, 87, 85, 85, 20]}, {'agent': [1] * 5}, {}))
        self.assertFalse(b.contention('agent-only', {'agent': [90, 87, 85, 84, 20]}, {'agent': [1] * 5}, {}))

    def test_switch_has_one_continuous_work_window_in_fixed_order(self):
        windows, active = b.timeline(dict(seconds=30, warmup=5, experiment='switch'), 0)
        self.assertEqual([item['policy'] for item in windows], list(b.TRANSITIONS))
        self.assertEqual(active['end_ns'], windows[-1]['end_ns'])
        self.assertTrue(all(a['end_ns'] < b_['transition_start_ns'] < b_['start_ns']
                            for a, b_ in zip(windows, windows[1:])))


class HostTest(unittest.TestCase):
    def test_phase_b_renderer_requires_verified_owned_process(self):
        items = [{'pid': 501, 'exe': '/opt/google/chrome/chrome', 'start_ticks': 67, 'threads': {601: [2]}}]
        with patch.object(b, 'read_command', return_value='chrome\x00--type=renderer\x00'), patch.object(
                b, 'matches', return_value=True), patch.object(Path, 'read_text', return_value='DedicatedWorker\n'):
            self.assertEqual(b.renderer_evidence(items), {501: {'start_ticks': 67, 'dedicated_worker_tids': [601]}})
        with patch.object(b, 'read_command', return_value='chrome\x00--type=gpu-process\x00'):
            with self.assertRaisesRegex(RuntimeError, 'renderer was verified'):
                b.renderer_evidence(items)

    def test_affinity_mismatch_on_verified_thread(self):
        with tempfile.TemporaryDirectory() as temp, patch('phase_b_host.Path') as path:
            task = Path(temp) / 'task'
            (task / '101').mkdir(parents=True)
            (task / '101/stat').write_text('101 (worker) ' + ' '.join(['0'] * 19 + ['42']))
            path.return_value.__truediv__.return_value.__truediv__.return_value = task
            observed = {'pid': 101, 'start_ticks': 42, 'cgroup': '/expected'}
            with patch.object(host, 'process_state', return_value=observed), patch.object(
                    host.os, 'sched_getaffinity', return_value={2, 6}):
                with self.assertRaisesRegex(RuntimeError, 'affinity'):
                    host.verify_threads(observed, {2, 4})

    def test_wrong_cgroup_blocks_real_members(self):
        recipe = {'agent': {'main': {'pid': 2, 'cgroup': '/expected'},
                            'scope': {'ControlGroup': '/expected', 'Id': 'foo.scope'}}}
        with tempfile.TemporaryDirectory() as path:
            cg = Path(path)
            (cg / 'group' / 'expected').mkdir(parents=True)
            for child in ('group', 'group/expected'):
                (cg / child / 'cgroup.events').write_text('populated 1\n')
            recipe['agent']['scope']['ControlGroup'] = '/group/expected'
            with patch.object(host, 'CGROUP', cg), patch.object(host, 'owned', return_value=recipe['agent']['scope']), patch.object(
                    host, 'children', return_value={2: {'pid': 2}, 7: {'pid': 7}}), patch.object(
                    host, 'members', return_value=[2]), patch.object(host, 'original_gone', return_value=False):
                with self.assertRaisesRegex(RuntimeError, 'leaked descendants'):
                    host.verify_roles(recipe, {2}, {'agent': {'ControlGroup': '/group'}})

    def test_empty_slice_vs_population(self):
        with tempfile.TemporaryDirectory() as temp:
            cg = Path(temp)
            (cg / 'arg.slice').mkdir()
            events = cg / 'arg.slice/cgroup.events'
            (cg / 'arg.slice/cgroup.procs').touch()
            owned = {'Id': 'arg.slice', 'ControlGroup': '/arg.slice'}
            response = 'Id=arg.slice\nLoadState=loaded\nActiveState=active\nControlGroup=/arg.slice'
            with patch.object(host, 'CGROUP', cg), patch.object(host, 'inventory', return_value=['arg.slice']), patch.object(
                    host, 'owned', return_value=owned), patch.object(host, 'systemctl', return_value=response), patch.object(
                    host, 'runtime_lock', side_effect=FileNotFoundError), patch.object(
                    host.subprocess, 'run', return_value=argparse.Namespace(returncode=1)):
                events.write_text('populated 0\n')
                self.assertEqual(host.no_arg(), {'arg.slice': owned})
                events.write_text('populated 1\n')
                with self.assertRaisesRegex(RuntimeError, 'residual'):
                    host.no_arg()

    def test_fails_closed_on_query_or_controller(self):
        with patch.object(host, 'runtime_lock', side_effect=FileNotFoundError), patch.object(
                host.subprocess, 'run', return_value=argparse.Namespace(returncode=0)):
            with self.assertRaisesRegex(RuntimeError, 'Controller'):
                host.no_arg()
        with patch.object(host, 'runtime_lock', side_effect=PermissionError):
            with self.assertRaises(PermissionError):
                host.no_arg()

    def test_applied_note_does_not_override_wrong_weight(self):
        groups = {role: {'ControlGroup': f'/{role}', 'Id': role} for role in host.ROLES}
        with patch.object(host, 'owned', side_effect=lambda key: groups[key]), patch.object(
                host, 'settings', return_value={'weight': 100, 'cpu_max': {'local': 'max 100000'}}):
            with self.assertRaisesRegex(RuntimeError, 'expected 400'):
                host.check_weights(groups, 'app')


class InputTest(unittest.TestCase):
    def test_input_readiness_requires_native_target_and_dom_hover(self):
        state = PageState(2, 150)
        page = {'document': 'a' * 20, 'visible': True, 'focus': True,
                'visibility_state': 'visible', 'action_at_center': True, 'progress': [0, 0]}
        state.post('progress', page)
        source = unittest.mock.Mock()
        source.focus_state.return_value = {'focused': True}
        source.pointer_state.side_effect = [{'ready': True}, {'ready': False}, {'ready': True}]
        record = {}
        with tempfile.TemporaryDirectory() as temp, patch('phase_b.time.sleep', side_effect=lambda _: state.post(
                'progress', {**page, 'action_under_pointer': True})) as pause:
            b.wait_for_chrome(Path(temp), state, source, record, 10, input_required=True)
        self.assertEqual(pause.call_count, 2)
        self.assertTrue(record['chrome_ready']['ready'])
        source.click.assert_not_called()

    def test_native_click_never_sends_input_to_unverified_pointer_target(self):
        source = X11.__new__(X11)
        source.x, source.xtst = unittest.mock.Mock(), unittest.mock.Mock()
        source.display, source.window = 1, 42
        source.check_owner = unittest.mock.Mock()
        source.focused = unittest.mock.Mock(return_value=True)
        source.pointer_state = unittest.mock.Mock(return_value={'ready': False, 'window_path': [91]})
        with self.assertRaisesRegex(RuntimeError, 'pointer is not ready'):
            source.click(time.monotonic_ns() + 10**9)
        source.xtst.XTestFakeButtonEvent.assert_not_called()
        source.x.XUngrabServer.assert_called_once_with(1)
        source.pointer_state.return_value = {'ready': True, 'window_path': [91, 42]}
        before, after = source.click(time.monotonic_ns() + 10**9)
        self.assertLessEqual(before, after)
        self.assertEqual(source.xtst.XTestFakeButtonEvent.call_args_list,
                         [unittest.mock.call(1, 1, 1, 0), unittest.mock.call(1, 1, 0, 0)])

    def test_readiness_waits_for_the_verified_x11_window(self):
        state = PageState(2, 150)
        state.post('progress', {'document': 'a' * 20, 'visible': True, 'focus': True,
                                'visibility_state': 'visible', 'action_at_center': True,
                                'progress': [0, 0]})
        source = unittest.mock.Mock()
        source.focus_state.side_effect = [
            {'test_window': 42, 'active_window': 13, 'input_focus': 13, 'focused': False},
            {'test_window': 42, 'active_window': 42, 'input_focus': 44, 'focused': True},
        ]
        record = {}
        with tempfile.TemporaryDirectory() as temp, patch('phase_b.time.sleep') as pause:
            root = Path(temp)
            b.wait_for_chrome(root, state, source, record, 10, activate=True)
            self.assertEqual(json.loads((root / 'chrome-readiness.json').read_text()), record['chrome_ready'])
        pause.assert_called_once()
        source.request_activation.assert_called_once()
        source.click.assert_not_called()
        self.assertTrue(record['chrome_ready']['ready'])

    def test_hung_display_fails_without_reusing_the_input(self):
        def timeout(argv, **kwargs):
            raise b.subprocess.TimeoutExpired(argv, kwargs['timeout'])

        with patch('phase_b_input.subprocess.run', side_effect=timeout):
            with self.assertRaisesRegex(RuntimeError, 'input is uncertain'):
                ChromeWindow(42, 10).click(time.monotonic_ns() + 10**9)

    def test_rejects_untrusted_stale_and_duplicate(self):
        state = PageState(1, 0)
        identity = {'document': 'a' * 20, 'visible': True, 'focus': True}
        state.post('progress', {**identity, 'progress': [1]})
        state.slot = 5
        state.post('armed', {**identity, 'sample_id': 5, 'hit': True, 'arm_ms': 2})
        state.post('response', {**identity, 'sample_id': 4, 'trusted': True})
        self.assertIsNone(state.response)
        state.input_started = True
        with self.assertRaisesRegex(RuntimeError, 'response'):
            state.post('response', {**identity, 'sample_id': 5, 'trusted': False})
        data = {**identity, 'sample_id': 5, 'trusted': True, 'origin_ms': 1, 'event_ms': 8, 'handler_ms': 10,
                'frame_ms': 20, 'target': 'action', 'event_type': 'click', 'button': 0, 'detail': 1}
        with self.assertRaisesRegex(RuntimeError, 'response'):
            state.post('response', {**data, 'target': 'another-element'})
        with self.assertRaisesRegex(RuntimeError, 'response'):
            state.post('response', {**data, 'detail': 0})
        state.post('response', data)
        self.assertEqual(state.response['latency_ms'], 10)
        with self.assertRaisesRegex(RuntimeError, 'duplicate'):
            state.post('response', data)

    def test_sample_uses_same_clock_elapsed_times_and_rejects_pre_dispatch_handler(self):
        for handler, expected in ((90, 'failed'), (165, 'ok')):
            state = PageState(1, 0)
            source = unittest.mock.Mock()
            started = time.monotonic_ns()

            def click(_):
                state.response = {'received_ns': started + 55_000_000, 'origin_ms': 1,
                                  'event_ms': 5, 'handler_ms': handler, 'latency_ms': 150}
                return started + 50_000_000, started + 52_000_000

            source.click.side_effect = click
            with patch('phase_b_input.time.sleep', side_effect=lambda _: setattr(
                    state, 'armed', (started, 100))):
                row = page_sample(state, source, lambda: None, {'sample_id': 1}, started + 10**9)
            self.assertEqual(row['status'], expected)
            self.assertIn('dispatch_end_ns', row)
            if expected == 'failed':
                self.assertNotIn('latency_ms', row)

    def test_page_focus_loss_during_workload_stops_later_input(self):
        state = PageState(2, 150)
        state.active = True
        state.post('progress', {'document': 'a' * 20, 'visible': True, 'focus': False,
                                'progress': [1, 2]})
        source = unittest.mock.Mock()
        row = page_sample(state, source, lambda: None, {'sample_id': 1}, time.monotonic_ns() + 10**9)
        self.assertEqual(row['status'], 'failed')
        self.assertIn('lost visibility or focus', row['reason'])
        source.click.assert_not_called()

    def test_positive_control_readiness_failure_preserves_expected_slots(self):
        with tempfile.TemporaryDirectory() as temp:
            config = {'seconds': 30, 'interval_ns': 800_000_000, 'delay_ms': 150}
            result = b.chrome_input_summary(Path(temp), config, {'status': 'failed', 'segments': []})
        self.assertEqual(result['app_expected'], 37)
        self.assertEqual(result['app_missing'], 37)
        self.assertEqual(result['app_samples'], 0)
        self.assertEqual(result['app_failed'], 0)
        self.assertEqual(result['app_dispatched'], 0)
        self.assertEqual(result['app_trusted_inputs'], 0)
        self.assertEqual(result['app_positive_control_pass'], 0)
        self.assertFalse(result['window_armed'])

    def test_missing_arm_sends_no_input_and_does_not_reuse_slot(self):
        state = PageState(0, 0)
        source = unittest.mock.Mock()
        row = page_sample(state, source, lambda: None, {'sample_id': 1}, time.monotonic_ns())
        self.assertEqual(row['status'], 'missing')
        source.click.assert_not_called()
        self.assertIsNone(state.slot)

    def test_window_failure_is_not_a_latency_sample(self):
        state = PageState(1, 0)
        source = unittest.mock.Mock()
        source.click.side_effect = RuntimeError('focus failed')
        with patch('phase_b_input.time.sleep', side_effect=lambda _: setattr(state, 'armed', (2, 1))):
            row = page_sample(state, source, lambda: None, {'sample_id': 1}, time.monotonic_ns() + 10**9)
        self.assertEqual(row['status'], 'failed')
        self.assertTrue(row['abort'])
        self.assertNotIn('latency_ms', row)


class AgentDeliveryTest(unittest.TestCase):
    def test_ordinary_agent_uses_the_configured_codex_installation(self):
        args = argparse.Namespace(root=Path('/tmp/arg24-trial'), role='agent')
        config = {'condition': 'no-arg', 'experiment': 'responsive',
                  'codex_bin': '/home/bench/.local/bin/codex'}
        with patch.object(b, 'verify_config', return_value=config), patch.object(b, 'prior_clean'), \
             patch.object(b, 'no_arg'), patch.object(Path, 'exists', return_value=False), \
             patch.object(b.os, 'chdir'), patch.object(b.os, 'execve') as execute:
            b.launch(args)
        _, argv, environment = execute.call_args.args
        self.assertEqual(argv[-1], config['codex_bin'])
        self.assertEqual(environment['PATH'].split(':')[0], '/home/bench/.local/bin')
        self.assertEqual(environment['HOME'], '/tmp/arg24-trial/home')

    def test_cli_path_and_codex_autogenerated_ui_preference(self):
        self.assertEqual(b.stage('/tmp/phase-b-trial'), Path('/tmp/phase-b-trial'))
        with self.assertRaises(argparse.ArgumentTypeError):
            b.stage('/tmp/phase b')
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'config.toml'
            path.write_text(b.CODEX_CONFIG + '\n[tui]\nscreen_reader_detection_done = true\n')
            b.verify_codex_config(path)
            path.write_text(path.read_text().replace('127.0.0.1:1','example.invalid'))
            with self.assertRaisesRegex(RuntimeError, 'preferences'):
                b.verify_codex_config(path)

    def test_namespace_pid_must_match_exact_verified_descendant_and_argv(self):
        root = Path('/tmp/phase-b-namespace')
        peer = {'pid': 801, 'cgroup': '/arg-agent.scope'}
        inside = {'pid': 802, 'cgroup': peer['cgroup'], 'start_ticks': 91}
        outside = {**inside, 'pid': 803, 'cgroup': '/elsewhere'}
        command = b'\0'.join(word.encode() for word in agent.worker_argv(root)) + b'\0'
        with patch.object(agent, 'children', return_value={802: inside, 803: outside}), patch.object(
                agent, 'matches', return_value=True), patch.object(Path, 'read_bytes', return_value=command), patch.object(
                Path, 'read_text', return_value='Name:\tpython3\nNSpid:\t802\t2\n'):
            observed = agent.bind_worker(root, peer, {'pid': 2, 'start_ticks': 91})
            self.assertEqual((observed['pid'], observed['sandbox_pid']), (802, 2))
            with self.assertRaisesRegex(RuntimeError, 'uniquely'):
                agent.bind_worker(root, peer, {'pid': 2, 'start_ticks': 92})

    def test_reports_compiler_subcommand_evidence_and_boundary_jobs(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            queue = root / 'gcc-0'
            queue.mkdir()
            args = dict(queue=0, cpu=2, cgroup='/owned', status='ok',
                        compiler_stages=[['5','1.2','2','cc1'], ['6','1.3','2','as']])
            observations = [dict(args, start_ns=2, end_ns=4), dict(args, start_ns=9, end_ns=11)]
            path = queue / 'jobs.jsonl'
            path.write_text(''.join(json.dumps(record) + '\n' for record in observations))
            segment = {'window': {'start_ns': 1, 'end_ns': 10}, 'metrics': {}}
            b.collect_jobs(root, [segment], [2], '/owned')
            self.assertEqual(segment['metrics']['agent_completed_jobs'], 1)
            self.assertEqual(segment['metrics']['agent_boundary_jobs'], 1)
            with self.assertRaisesRegex(RuntimeError, 'placement'):
                b.collect_jobs(root, [segment], [2], '/other')


class SelectionTest(unittest.TestCase):
    def write_trials(self, directory, masks, host_profile=None):
        paths = []
        for mask in masks:
            for i, scenario in enumerate(('agent-only', 'app-only', 'responsive', 'responsive')):
                path = directory / str(len(paths))
                path.mkdir()
                paths.append(path)
                (path / 'cleanup.json').write_text('{"ok":true}')
                metrics = dict(_contention_eligible=True, _latency_comparable=True,
                               app_p95_ms=10000 if len(mask) == 2 else .01)
                config = dict(purpose='pilot', condition='balanced', cpus=mask, delay_ms=0,
                              experiment=scenario, seconds=10, warmup=5, repeat=2 if i == 3 else 1)
                if host_profile is not None:
                    config['host_profile'] = host_profile
                (path / 'trial.json').write_text(json.dumps(
                    dict(config=config, status='ok', segments=[dict(metrics=metrics)])))
        return paths

    def test_candidate_selection_does_not_use_p95_and_keeps_failed_rows(self):
        with tempfile.TemporaryDirectory() as temp:
            paths = self.write_trials(Path(temp), b.MASKS)
            self.assertEqual(b.choose(paths)['selected'], b.MASKS[0])
            (paths[0] / 'cleanup.json').write_text('{"ok":false}')
            result = b.choose(paths)
            self.assertEqual(result['selected'], b.MASKS[1])
            self.assertFalse(result['trials'][0]['eligible'])
            with self.assertRaisesRegex(RuntimeError, 'incomplete'):
                b.choose(paths[1:])

    def test_utm_pilot_uses_available_four_cpu_candidate_and_rejects_mixed_trials(self):
        with tempfile.TemporaryDirectory() as temp:
            masks = ((2, 4), (1, 2, 4, 5), (2,))
            paths = self.write_trials(Path(temp), masks, 'utm-6vcpu')
            (paths[0] / 'cleanup.json').write_text('{"ok":false}')
            self.assertEqual(b.choose(paths, 'utm-6vcpu')['selected'], masks[1])
            with self.assertRaisesRegex(RuntimeError, 'unexpected'):
                b.choose(paths)

    def test_utm_cpu_plan_leaves_observer_cores_and_preserves_wslg_profile(self):
        def topology(path):
            return path.parent.parent.name.removeprefix('cpu')

        with patch.object(b.os, 'sched_getaffinity', return_value=set(range(6)), create=True), \
             patch.object(Path, 'read_text', autospec=True, side_effect=topology):
            self.assertEqual(b.cpu_plan([1, 2, 4, 5], 'utm-6vcpu')['observer'], [0, 3])
            with self.assertRaisesRegex(RuntimeError, 'unavailable'):
                b.cpu_plan([1, 2, 4, 5])

    def test_series_blocks_after_failed_cleanup(self):
        with tempfile.TemporaryDirectory() as temp:
            first, second = [Path(temp) / n for n in ('first', 'second')]
            first.mkdir()
            second.mkdir()
            (first / 'started.json').write_text('{}')
            with self.assertRaisesRegex(RuntimeError, 'cleanup'):
                b.prior_clean(second)
            (first / 'cleanup.json').write_text('{"ok":true}')
            b.prior_clean(second)


if __name__ == '__main__':
    unittest.main()
