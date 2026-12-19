"""Fixed local workload launched by the verified Codex App Server."""

from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import sys
import time

from evidence import process, require
from workload import await_file, sleep_until, write_json


def compile_queue(root, config, index, window):
    cpu = config['cpus'][index]
    os.sched_setaffinity(0, {cpu})
    directory = root / f'gcc-{index}'
    directory.mkdir(mode=0o700)
    group = process(os.getpid())['cgroup']
    verify_log = directory / 'compiler-stages.log'
    env = {**os.environ, 'ARG_BENCH_GCC_CPU': str(cpu), 'ARG_BENCH_GCC_CGROUP': group,
           'ARG_BENCH_GCC_LOG': str(verify_log)}
    with (directory / 'jobs.jsonl').open('x', buffering=1) as log:
        while time.monotonic_ns() < window['end_ns']:
            start = time.monotonic_ns()
            first = verify_log.stat().st_size if verify_log.exists() else 0
            child = subprocess.Popen(
                ['/usr/bin/gcc', '-wrapper', str(root / 'gcc-guard'), '-std=c11', '-O2', '-Wall', '-Wextra', '-c',
                 str(root / 'compile-input.c'), '-o', str(directory / 'job.o')],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env,
            )
            try:
                row = process(child.pid)
                require(os.sched_getaffinity(child.pid) == {cpu}, 'GCC did not inherit queue affinity')
                require(row['cgroup'] == group, 'GCC left the verified Agent scope')
                code = child.wait(timeout=10)
                stages = []
                if verify_log.exists():
                    with verify_log.open() as observed:
                        observed.seek(first)
                        stages = [line.split() for line in observed]
                require(code != 0 or {line[3] for line in stages} >= {'cc1', 'as'},
                        'GCC subcommand placement evidence is incomplete')
            except (OSError, RuntimeError, subprocess.SubprocessError) as error:
                if child.poll() is None:
                    child.kill()
                    child.wait()
                log.write(json.dumps({'start_ns': start, 'end_ns': time.monotonic_ns(),
                                      'status': 'failed', 'error': str(error), 'queue': index, 'cpu': cpu}) + '\n')
                raise
            row.update(compiler_stages=stages, start_ns=start, end_ns=time.monotonic_ns(), status='ok' if code == 0 else 'failed',
                       returncode=code, queue=index, cpu=cpu)
            log.write(json.dumps(row) + '\n')
            require(code == 0, f'GCC queue {index} exited with {code}')


def spin_queue(root, config, index, window):
    cpu = config['cpus'][index]
    os.sched_setaffinity(0, {cpu})
    with (root / f'spin-{index}.json').open('x') as output:
        with subprocess.Popen([str(root / 'spin')], stdin=subprocess.PIPE, stdout=output, text=True) as child:
            try:
                write_json(root / f'spin-{index}-pid.json', {**process(child.pid), 'cpu': cpu})
                seconds = max(1, (window['stop_ns'] - time.monotonic_ns()) / 1e9 + 5)
                child.communicate(f"{window['start_ns']} {window['end_ns']} {window['stop_ns']}\n",
                                  timeout=seconds)
                require(child.returncode == 0, f'C worker {index} exited with {child.returncode}')
            finally:
                if child.poll() is None:
                    child.kill()
                    child.wait()


def run(root):
    config = json.loads((root / 'config.json').read_text())
    os.sched_setaffinity(0, set(config['cpus']))
    identity = process(os.getpid())
    require(not (root / 'agent-ready.json').exists(), 'this trial already received an Agent command')
    write_json(root / 'agent-ready.json', identity)
    status = {'status': 'failed'}
    try:
        window = json.loads(await_file(root / 'work-window.json', 180).read_text())
        sleep_until(window['warmup_ns'])
        require(time.monotonic_ns() < window['start_ns'], 'Agent missed the warm-up')
        worker = compile_queue if config['experiment'] in ('responsive', 'agent-only') else spin_queue
        with ThreadPoolExecutor(max_workers=len(config['cpus'])) as pool:
            futures = [pool.submit(worker, root, config, n, window) for n, _ in enumerate(config['cpus'])]
            for future in futures:
                future.result()
        status = {'status': 'ok'}
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        status['error'] = str(error)
        raise
    finally:
        write_json(root / 'agent-done.json', {**status, 'finished_ns': time.monotonic_ns()})


if __name__ == '__main__':
    run(Path(sys.argv[1]).resolve(strict=True))
