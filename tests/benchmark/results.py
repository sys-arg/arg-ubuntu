"""Calculate trial metrics and export long-form CSV files."""

import csv
import hashlib
import json
import math
from pathlib import Path
from statistics import mean, stdev

from evidence import require
from workload import SECOND

ROLES = ('agent', 'app')
FACTORS = ('cpu', 'seconds', 'warmup_s', 'interval_s', 'delay_ms', 'gcc_version', 'chrome_version',
           'source_revision')
RESPONSE_COUNTS = {'app_expected', 'app_samples', 'app_failed', 'app_missing', 'app_missing_rate'}
LATENCY_FIELDS = {'app_mean_ms', 'app_p95_ms'}
CHROME_SUCCESS_PERCENT = 99
POSITIVE_CONTROL_FIELD = 'app_positive_control_pass'


def digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def finite_number(value):
    return type(value) in (int, float) and math.isfinite(value)


def set_metrics(record, values, *, valid=True, reason=None):
    record.setdefault('metrics', {}).update(values)
    states = record.setdefault('metric_states', {})
    for key, value in values.items():
        states[key] = {
            'collected': value is not None,
            'valid': valid and value is not None,
            'comparable': valid and value is not None and reason is None,
            'reason': reason if reason else ('value unavailable' if value is None else None),
        }


def exclude(record, names, reason, *, invalid=False):
    for key in names:
        state = record.setdefault('metric_states', {}).setdefault(
            key, {'collected': False, 'valid': False, 'comparable': False, 'reason': None})
        state['comparable'] = False
        if invalid:
            state['valid'] = False
        state['reason'] = ' | '.join(dict.fromkeys(item for item in (state['reason'], reason) if item))


def measurement_condition_failure(record):
    checks = record.get('measurement_checks', {})
    for name in ('start', 'end', 'environment'):
        check = checks.get(name, {})
        if check.get('status') != 'passed':
            reason = check.get('reason') or record.get('error')
            detail = f': {reason}' if reason else ''
            return f'{name} measurement conditions not verified{detail}'
    return None


def condition_dependent_metrics(record):
    names = set(record.get('metrics', {})) | set(record.get('metric_states', {}))
    prefixed = {key for key in names if key.startswith(('agent_', 'app_', 'controller_'))}
    return prefixed - RESPONSE_COUNTS - {POSITIVE_CONTROL_FIELD}


def positive_control_failure(record, status):
    reason = measurement_condition_failure(record)
    if reason:
        return reason
    if record.get('worker_window_verified') is not True:
        return record.get('worker_window_reason') or 'required workloads did not cover the full measurement window'
    metrics = record['metrics']
    if (metrics.get('app_expected'), metrics.get('app_samples')) != (37, 37):
        return 'positive control requires all 37 scheduled responses'
    p95 = record.get('metric_states', {}).get('app_p95_ms', {})
    if not p95.get('comparable'):
        return p95.get('reason') or 'Chrome P95 is not comparable'
    delay = record.get('config', {}).get('delay_ms')
    if not finite_number(delay) or delay <= 0:
        return 'invalid positive control delay'
    threshold = max(120, 0.8 * delay)
    value = metrics.get('app_p95_ms')
    if value is None or value < threshold:
        return f'positive control requires Chrome P95 at or above {threshold:g} ms'
    if status != 'ok':
        return f"trial status {status}: {record.get('error') or 'trial validation incomplete'}"
    return None


def report_error(errors, path, line, error, affected):
    entry = {'file': str(path), 'line': line, 'type': type(error).__name__,
             'reason': str(error), 'affected': affected}
    if errors is None:
        raise ValueError(f'{path.name}:{line or 1}: {type(error).__name__}: {error}') from error
    errors.append(entry)


def read_jsonl(path, errors=None, *, validator=None, affected=None):
    rows = []
    try:
        with path.open('rb') as stream:
            for number, line in enumerate(stream, 1):
                try:
                    row = json.loads(line.decode('utf-8'))
                    require(isinstance(row, dict), 'expected a JSON object')
                    if validator:
                        validator(row)
                    rows.append(row)
                except (ValueError, RuntimeError, KeyError, TypeError, OverflowError) as error:
                    report_error(errors, path, number, error, affected)
    except FileNotFoundError:
        pass
    except OSError as error:
        report_error(errors, path, None, error, affected)
    return rows


def response_row(row):
    require(row['phase'] in ('measurement', 'warmup') and row['status'] in ('ok', 'failed', 'missing')
            and type(row['sample_id']) is int and type(row['planned_ns']) is int,
            'invalid Chrome response row')
    if row['status'] == 'ok':
        require(finite_number(row['latency_ms']) and row['latency_ms'] >= 0, 'invalid Chrome response delay')


def response_validator(window=None, interval_ns=None):
    ids = set()
    slots = set()
    phases = {}
    warmup = None
    if window:
        start, end = window['start_ns'], window['end_ns']
        warmup = window['warmup_ns']
        require(type(start) is int and type(end) is int and 0 <= start < end and
                type(interval_ns) is int and interval_ns > 0 and
                type(warmup) is int and 0 <= warmup <= start,
                'invalid Chrome response schedule')
        phases['measurement'] = (start, end)
        phases['warmup'] = (warmup, start)

    def validate(row):
        response_row(row)
        sample_id, planned = row['sample_id'], row['planned_ns']
        slot = (row['phase'], planned)
        require(sample_id >= 0 and planned >= 0, 'invalid Chrome sample ID or planned time')
        require(sample_id not in ids, f'duplicate Chrome sample ID {sample_id}')
        require(slot not in slots, f'duplicate Chrome planned slot {planned}')
        if phases:
            require(row['phase'] in phases, 'Chrome sample phase lacks a scheduled window')
            start, end = phases[row['phase']]
            require(start <= planned <= end - interval_ns and (planned - start) % interval_ns == 0,
                    f'Chrome sample outside scheduled slots: {planned}')
        if warmup is not None:
            require(sample_id == planned - warmup, 'Chrome sample ID does not match scheduled slot')
        ids.add(sample_id)
        slots.add(slot)

    return validate


def job_row(row):
    require(type(row['start_ns']) is int and type(row['end_ns']) is int and
            row['start_ns'] < row['end_ns'] and row['status'] in ('ok', 'failed'), 'invalid GCC job row')


def spin_metrics(role, spin, window):
    start, end = window['start_ns'], window['end_ns']
    duration = end - start
    tolerance = min(duration // 10, 250_000_000)
    bins = spin['bins']
    require(spin['start_ns'] == start and spin['end_ns'] == end and
            spin['first_ns'] < start and spin['last_ns'] >= end and
            start <= spin['sampled_start_ns'] <= start + tolerance and
            end <= spin['sampled_end_ns'] <= end + tolerance, f'{role} spin missed the measurement window')
    require(len(bins) == 5 and all(type(count) is int and count >= 0 for count in bins) and
            spin['batches'] == sum(bins) and spin['iterations_per_batch'] == 32768 and
            type(spin['cpu_ns']) is int and spin['cpu_ns'] >= 0, f'{role} has invalid spin evidence')
    iterations = spin['batches'] * spin['iterations_per_batch']
    return {f'{role}_spin_iterations': iterations,
            f'{role}_spin_iterations_per_s': iterations * SECOND / duration,
            f'{role}_worker_cpu_percent': spin['cpu_ns'] * 100 / duration}


def contention_failure(record):
    if record['experiment'] != 'share':
        return None
    for role in ROLES:
        spin = record.get('spin_evidence', {}).get(role, {})
        cpu = record['metrics'].get(f'{role}_worker_cpu_percent', 0)
        group_usage = record['metrics'].get(f'{role}_usage_usec', 1)
        if not spin or not all(spin['bins']) or cpu <= 0 or group_usage <= 0:
            return f'{role} lacks CPU use and complete C batches in all five measurement intervals'
    if sum(record['metrics'][f'{role}_worker_cpu_percent'] for role in ROLES) < 85:
        return 'combined C-worker CPU time is below 85% of the single-CPU measurement window'
    return None


def cpu_metrics(record):
    result = {}
    usage = []
    weights = []
    for role in ROLES:
        start, end = (record[key][role] for key in ('cpu_start', 'cpu_end'))
        require(start['inode'] == end['inode'] == record['first'][role]['group_inode'],
                f'{role} sampled cgroup changed identity')
        elapsed = (end['read_before_ns'] + end['read_after_ns'] -
                   start['read_before_ns'] - start['read_after_ns']) / (2 * SECOND)
        delta = end['cpu_stat']['usage_usec'] - start['cpu_stat']['usage_usec']
        require(elapsed > 0 and delta >= 0, f'{role} CPU counter or time went backwards')
        weight = record['last'][role]['group_settings']['weight']
        require(1 <= weight <= 10000, f'{role} kernel CPU weight is out of range')
        if 'scope_cpu_start' in record:
            scope_start, scope_end = (record[key][role] for key in ('scope_cpu_start', 'scope_cpu_end'))
            require(scope_start['inode'] == scope_end['inode'] == record['first'][role]['scope_inode'],
                    f'{role} sampled scope changed identity')
            scope_delta = scope_end['cpu_stat']['usage_usec'] - scope_start['cpu_stat']['usage_usec']
            require(scope_delta >= 0, f'{role} scope CPU counter went backwards')
            memory = scope_end.get('memory_current_bytes')
            result.update({f'{role}_scope_usage_usec': scope_delta,
                           f'{role}_scope_memory_mib': memory / 2**20 if memory is not None else None})
        usage.append(delta)
        weights.append(weight)
        result.update({f'{role}_usage_usec': delta, f'{role}_elapsed_s': elapsed,
                       f'{role}_cpu_percent': delta / (elapsed * 10_000), f'{role}_weight': weight})
    for role, delta, weight in zip(ROLES, usage, weights, strict=True):
        result[f'{role}_observed_share_percent'] = delta * 100 / sum(usage) if sum(usage) else None
        if record['experiment'] == 'share':
            result[f'{role}_theory_share_percent'] = weight * 100 / sum(weights)
    return result


def latency_metrics(samples, expected, *, start_ns=None, interval_ns=None):
    measured = [sample for sample in samples if sample['phase'] == 'measurement']
    ids = {sample['sample_id'] for sample in measured}
    require(len(ids) == len(measured), 'duplicate Chrome response sample ID')
    if start_ns is not None:
        planned = {sample['planned_ns'] - start_ns for sample in measured}
        require(len(planned) == len(measured) and
                all(0 <= offset < expected * interval_ns and offset % interval_ns == 0 for offset in planned),
                'Chrome response does not match a unique measurement slot')
    require(all(sample['status'] in ('ok', 'failed', 'missing') for sample in measured),
            'invalid Chrome response status')
    successes = sorted(sample['latency_ms'] for sample in measured if sample['status'] == 'ok')
    require(all(math.isfinite(value) and value >= 0 for value in successes), 'invalid Chrome response delay')
    failed = sum(sample['status'] == 'failed' for sample in measured)
    require(len(measured) <= expected, 'more response samples than scheduled')
    missing = expected - len(successes) - failed
    return {
        'app_expected': expected, 'app_samples': len(successes), 'app_failed': failed,
        'app_missing': missing, 'app_missing_rate': missing / expected if expected else None,
        'app_mean_ms': mean(successes) if successes else None,
        'app_p95_ms': successes[math.ceil(0.95 * len(successes)) - 1] if successes else None,
    }


def job_metrics(jobs, window):
    start, end = window['start_ns'], window['end_ns']
    finished = [job for job in jobs if start <= job['start_ns'] < job['end_ns'] <= end]
    durations = [(job['end_ns'] - job['start_ns']) * 1000 / SECOND
                 for job in finished if job['status'] == 'ok']
    overlaps = [job for job in jobs if job['start_ns'] < end and job['end_ns'] > start]
    return {
        'agent_completed_jobs': len(durations), 'agent_jobs_per_s': len(durations) * SECOND / (end - start),
        'agent_mean_job_ms': mean(durations) if durations else None,
        'agent_failed_jobs': sum(job['status'] != 'ok' for job in overlaps),
        'agent_boundary_jobs': len(overlaps) - len(finished),
    }


def controller_metrics(samples):
    require(len(samples) >= 2, 'Controller needs two samples')
    before, after = samples[0], samples[-1]
    ticks_per_second = before['ticks_per_second']
    require(ticks_per_second > 0, 'invalid Controller tick frequency')
    elapsed = (after['monotonic_ns'] - before['monotonic_ns']) / SECOND
    delta = after['cpu_ticks'] - before['cpu_ticks']
    require(elapsed > 0 and delta >= 0, 'Controller CPU counter or time went backwards')
    return {'controller_elapsed_s': elapsed, 'controller_cpu_ticks': delta,
            'controller_cpu_seconds': delta / ticks_per_second,
            'controller_cpu_percent': delta * 100 / (ticks_per_second * elapsed),
            'controller_rss_mean_mib': mean(sample['rss_bytes'] for sample in samples) / 2**20,
            'controller_rss_peak_mib': max(sample['rss_bytes'] for sample in samples) / 2**20,
            'controller_samples': len(samples)}


def csv_file(path, rows, fields):
    fields = [*fields, *sorted(set().union(*(row.keys() for row in rows)) - set(fields))]
    with path.open('x', newline='') as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)


def trial_record(path):
    record = json.loads(path.read_text(encoding='utf-8'))
    require(isinstance(record, dict) and type(record.get('schema')) is int and record['schema'] in (1, 2),
            'unsupported trial format or schema')
    for key in ('phase', 'experiment', 'policy', 'condition', 'status'):
        require(isinstance(record[key], str), f'invalid trial {key}')
    require(record['phase'] in ('A', 'B') and record['status'] in ('ok', 'partial', 'failed'),
            'invalid trial phase or status')
    require(type(record['repeat']) is int and record['repeat'] >= 1, 'invalid trial repeat')
    for key in ('config', 'metrics', 'environment', 'monitor', 'metric_states', 'provenance', 'measurement_checks'):
        require(isinstance(record.get(key, {}), dict), f'invalid trial {key}')
    require(all(isinstance(check, dict) for check in record.get('measurement_checks', {}).values()),
            'invalid measurement check')
    require(all(value is None or finite_number(value) for value in record.get('metrics', {}).values()),
            'invalid trial metric value')
    states = record.get('metric_states', {})
    require(all(isinstance(state, dict) and
                all(type(state.get(key)) is bool for key in ('collected', 'valid', 'comparable')) and
                (state.get('reason') is None or isinstance(state.get('reason'), str))
                for state in states.values()), 'invalid metric validity')
    controller = record.get('controller', [])
    require(isinstance(controller, list) and all(isinstance(sample, dict) for sample in controller),
            'invalid Controller sample data')
    for key in ('controller_mode', 'product_revision', 'product_binary_sha256'):
        require(record.get(key) is None or isinstance(record[key], str), f'invalid trial {key}')
    return record


def export_responses(path, record, errors):
    window = record.get('window')
    config = record.get('config', {})
    if record['experiment'] != 'responsive' or not window:
        if record['experiment'] == 'responsive' and (
            path.exists() or any(record.get('metric_states', {}).get(key, {}).get('comparable')
                                 for key in LATENCY_FIELDS)
        ):
            report_error(errors, path, None, ValueError('Chrome measurement schedule unavailable'), 'Chrome')
        return read_jsonl(path, errors, validator=response_validator(), affected='Chrome')
    try:
        start, end = window['start_ns'], window['end_ns']
        interval = round(config['interval_s'] * SECOND)
        require(end - start == round(config['seconds'] * SECOND), 'Chrome window differs from configured duration')
        validate = response_validator(window, interval)
        expected = (end - start) // interval
    except (ValueError, RuntimeError, KeyError, TypeError, OverflowError) as error:
        report_error(errors, path, None, error, 'Chrome')
        return read_jsonl(path, errors, validator=response_validator(), affected='Chrome')

    error_count = len(errors)
    rows = read_jsonl(path, errors, validator=validate, affected='Chrome')
    if len(errors) == error_count:
        values = latency_metrics(rows, expected, start_ns=start, interval_ns=interval)
        metrics = record.get('metrics', {})
        if any(metrics[key] != value for key, value in values.items() if key in metrics):
            report_error(errors, path, None, ValueError('Chrome raw responses disagree with recorded metrics'), 'Chrome')
        elif expected == 0 or values['app_samples'] * 100 < CHROME_SUCCESS_PERCENT * expected:
            exclude(record, LATENCY_FIELDS, f'Chrome success below {CHROME_SUCCESS_PERCENT}% of scheduled slots')
    return rows


def summarize(inputs, output):
    sources = sorted({path for source in inputs for path in (
        [source] if source.is_file() else source.rglob('trial.json')
    )})
    require(sources, 'no trial.json files found')
    trials, samples, jobs, controller, validity, errors = [], [], [], [], [], []
    common = ('trial', 'phase', 'experiment', 'policy', 'repeat', 'condition', 'status')
    columns = ('phase', 'experiment', 'policy', 'condition', *FACTORS, 'kernel',
               'controller_mode', 'monitor_state', 'product_revision', 'product_binary_sha256',
               'benchmark_git_sha', 'benchmark_sha256', 'settings_sha256', 'environment_sha256', 'baseline_layout')
    groups = {}
    for path in sources:
        try:
            record = trial_record(path)
        except (OSError, ValueError, RuntimeError, KeyError, TypeError, OverflowError) as error:
            report_error(errors, path, getattr(error, 'lineno', None), error, 'entire trial')
            continue
        entry = {key: record[key] for key in common[1:]}
        entry['trial'] = str(path.parent)
        config = record.get('config', {})
        env = record.get('environment', {})
        metrics = record.get('metrics', {})
        states = record.get('metric_states', {})
        if not record.get('provenance', {}).get('content_sha256'):
            for name in set(metrics) | set(states):
                exclude(record, [name], 'trial lacks verified benchmark content identity')
            states = record.get('metric_states', {})
        previous_error_count = len(errors)
        app_rows = export_responses(path.parent / 'app-responses.jsonl', record, errors)
        if len(errors) != previous_error_count:
            reason = errors[previous_error_count]['reason']
            exclude(record, LATENCY_FIELDS | RESPONSE_COUNTS, f'Chrome raw data rejected: {reason}', invalid=True)
        previous_jobs_error_count = len(errors)
        job_rows = read_jsonl(path.parent / 'agent-jobs.jsonl', errors, validator=job_row, affected='GCC')
        if len(errors) != previous_jobs_error_count:
            exclude(record, ('agent_completed_jobs', 'agent_jobs_per_s', 'agent_mean_job_ms',
                             'agent_failed_jobs', 'agent_boundary_jobs'), 'damaged GCC raw data', invalid=True)
        if len(errors) != previous_error_count:
            entry['status'] = 'failed'
        if 'measurement_checks' in record:
            reason = measurement_condition_failure(record)
            if reason:
                exclude(record, condition_dependent_metrics(record), reason)
        if metrics.get(POSITIVE_CONTROL_FIELD) == 1:
            reason = positive_control_failure(record, entry['status'])
            if reason:
                set_metrics(record, {POSITIVE_CONTROL_FIELD: 0}, reason=reason)
        states = record.get('metric_states', {})
        errors_for_trial = errors[previous_error_count:]
        messages = [record.get('error'), record.get('raw_data_error')]
        messages.extend(f"{Path(e['file']).name}:{e['line'] or 1}: {e['type']}: {e['reason']}"
                        for e in errors_for_trial)
        row = {**entry, **metrics, **{key: config.get(key) for key in FACTORS},
               'error': ' | '.join(dict.fromkeys(str(e) for e in messages if e)),
               'kernel': env.get('kernel'), 'controller_mode': record.get('controller_mode'),
               'monitor_state': record.get('monitor', {}).get('state'),
               'product_revision': record.get('product_revision'),
               'product_binary_sha256': record.get('product_binary_sha256'),
               'baseline_layout': record.get('baseline_layout'),
               'benchmark_git_sha': record.get('provenance', {}).get('benchmark_git_sha'),
               'benchmark_sha256': record.get('provenance', {}).get('content_sha256'),
               'settings_sha256': digest(config), 'environment_sha256': digest(env)}
        # Malformed values in grouping metadata must not prevent healthy trials from exporting.
        if any(value is not None and type(value) not in (str, int, float, bool)
               for value in (row[column] for column in columns)):
            report_error(errors, path, None, ValueError('invalid grouping metadata'), 'entire trial')
            continue
        trials.append(row)
        identity = {key: entry[key] for key in ('trial', 'experiment', 'policy', 'repeat', 'condition')}
        samples.extend({**sample, **identity, 'trial_phase': entry['phase']} for sample in app_rows)
        jobs.extend({**job, **identity, 'trial_phase': entry['phase']} for job in job_rows)
        controller.extend({**sample, **identity, 'trial_phase': entry['phase']} for sample in record.get('controller', []))
        for field in sorted(set(metrics) | set(states)):
            state = states.get(field, {'collected': metrics.get(field) is not None, 'valid': False,
                                       'comparable': False, 'reason': 'metric validity unavailable'})
            validity.append({**identity, 'trial_phase': entry['phase'], 'metric': field, 'value': metrics.get(field),
                             'trial_status': entry['status'], **state})
        key = tuple(row[column] for column in columns)
        groups.setdefault(key, []).append((row, states))

    aggregate = []
    for key, entries in groups.items():
        group = dict(zip(columns, key, strict=True))
        group.update(trials=len(entries), **{status: sum(row['status'] == status for row, _ in entries)
                                             for status in ('ok', 'partial', 'failed')})
        fields = sorted({field for _, states in entries for field in states})
        for field in fields or [None]:
            included = [row for row, states in entries if row.get(field) is not None and
                        states.get(field, {}).get('comparable', False)]
            excluded = sorted({states.get(field, {}).get('reason') or 'metric unavailable'
                               for row, states in entries if row not in included})
            values = [row[field] for row in included]
            aggregate.append({**group, 'metric': field, 'n': len(values), 'excluded': len(entries) - len(values),
                              'exclusion_reasons': ' | '.join(excluded),
                              'n_partial': sum(row['status'] == 'partial' for row in included),
                              'n_failed': sum(row['status'] == 'failed' for row in included),
                              'mean': mean(values) if values else None,
                              'sample_stdev': stdev(values) if len(values) > 1 else None})
    output.mkdir(mode=0o700)
    csv_file(output / 'trials.csv', trials, common)
    csv_file(output / 'responses.csv', samples, ('trial', 'trial_phase', 'sample_id', 'phase', 'status'))
    csv_file(output / 'jobs.csv', jobs, ('trial', 'trial_phase', 'start_ns', 'end_ns', 'status'))
    csv_file(output / 'controller.csv', controller, ('trial', 'trial_phase', 'monotonic_ns', 'cpu_ticks', 'rss_bytes'))
    csv_file(output / 'metric_validity.csv', validity, ('trial', 'trial_phase', 'metric', 'value', 'collected',
                                                       'valid', 'comparable', 'reason', 'trial_status'))
    csv_file(output / 'data_errors.csv', errors, ('file', 'line', 'type', 'affected', 'reason'))
    csv_file(output / 'summary.csv', aggregate, (*columns, 'metric', 'trials', 'ok', 'partial', 'failed',
                                                 'n', 'excluded', 'exclusion_reasons', 'n_partial', 'n_failed',
                                                 'mean', 'sample_stdev'))
