# ARG 발표용 성능 측정

## 범위와 현재 상태

Phase A는 systemd 사용자 관리자 아래에 임시 형제 scope를 만들고 Linux cgroup v2의 `CPUWeight` 배분을 측정한다. Phase B는 실제 ARG의 Run, Weight, Monitor를 사용하고, ARG가 소유한 형제 slice와 그 아래 관리 scope를 읽는다. Phase A 데이터에는 `phase=A`, 제품 관측 데이터에는 `phase=B`가 붙는다. [성능 평가 #24](https://github.com/sys-arg/arg-ubuntu/issues/24) · [MVP 방향 #46](https://github.com/sys-arg/arg-ubuntu/issues/46) · [12월 5일 준비 요청](https://github.com/sys-arg/arg-ubuntu/issues/24#issuecomment-7375994506)

| 환경 및 선행 작업 | 확인 결과 |
| --- | --- |
| 현재 환경 | Ubuntu 24.04.4 LTS, x86_64, 일반 사용자, Linux `6.18.33.2-microsoft-standard-WSL2`, systemd `255.4-1ubuntu8.19`, cgroup v2, 허용 논리 CPU 0–19, Google Chrome `158.0.8127.88` 실행 파일 확인 |
| 작업 기준 | `test/24-performance-benchmark`의 HEAD 및 두 실측의 벤치마크 기준 SHA는 `fdd3ba961dfa5d77ce5485c90f39e316d7f941b4`. 결과 분석 때 확인한 로컬 추적 참조 `origin/dev`와 원격 `dev`는 모두 `3340716fe1082f698357d6051c6af4fadcfc51aa` |
| 필수 선행 | [#10](https://github.com/sys-arg/arg-ubuntu/issues/10), [#14](https://github.com/sys-arg/arg-ubuntu/issues/14) 모두 GitHub `CLOSED / COMPLETED` |
| 제품 연동 | #12 Registry는 PR #44로 `dev`에 병합되어 `CLOSED / COMPLETED`다. [#22](https://github.com/sys-arg/arg-ubuntu/issues/22)와 [#23](https://github.com/sys-arg/arg-ubuntu/issues/23)은 열려 있다. [PR #48](https://github.com/sys-arg/arg-ubuntu/pull/48)의 1차 Controller 기록은 실제 Weight와 빈 Monitor까지 확인했으며, 해당 버전의 Run은 미연결 상태였다. |
| 실측 | Phase A 본 측정 CPU Share 12회, idle 12회, Chrome·GCC 12회와 별도 최신 양성 대조 1회가 모두 `ok`다. 최신 양성 대조는 37/37, P95 159.40 ms, 최종 통과 플래그 1이다. Phase B와 Controller 오버헤드는 미측정이다. [Phase A 실측 결과](#phase-a-실측-결과) |

기존 `~/arg-evaluation`의 Chrome 로컬 페이지와 `interaction_collector.py`, 반복 빌드 `run_workload.py`, 응답 측정 기록을 읽기 전용으로 검토했다. 새 도구는 CDP 클릭, 페이지 시계의 이벤트-프레임 지연, 반복 빌드의 경계 처리 방법을 재사용한다. 이번 저장소에 단일 클릭 페이지와 단일 컴파일 작업을 두어 외부 워크스페이스 의존성을 없앴다. 기존 반응성 차이가 일관되지 않았으므로 CPU Share, 반응 지연, Agent 작업량은 각각 실제 값을 보고한다. [새 로컬 페이지](https://github.com/sys-arg/arg-ubuntu/blob/8c91a04f4f44387dcfa8190bc87115c9f91c6f40/tests/benchmark/app.html) · [CDP 클릭 API](https://chromedevtools.github.io/devtools-protocol/tot/Input/#method-dispatchMouseEvent)

## 환경 준비

저장소 루트에서 Bash로 실행한다. 일반 사용자 계정, CPU controller가 사용자 관리자에 제공되는 cgroup v2, systemd 사용자 버스, GCC와 Python 3가 필요하다. 반응성 실험은 WSLg 또는 Ubuntu 데스크톱의 실제 Chrome 창을 사용한다. 브라우저는 시행별 새 프로필과 자동 할당된 루프백 CDP 포트로 연다. 클라우드 계정이나 외부 페이지가 필요하지 않다. [Chrome 프로필과 원격 디버깅 옵션](https://developer.chrome.com/blog/remote-debugging-port)

```bash
cd /home/peter/arg-ubuntu-benchmark
export PYTHONDONTWRITEBYTECODE=1
bench=tests/benchmark/benchmark.py
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
python3 "$bench" preflight
run=$(mktemp -d /tmp/arg-benchmark.XXXXXXXX)
cpu=2  # preflight의 allowed_cpus에 포함된 논리 CPU로 바꾼다.
```

실행 전에 #12 및 #23의 같은 계정 검증 예약과 겹치지 않는 시간대를 확인하고, 다른 빌드 및 고부하 작업을 마친다. `--exclusive`는 해당 시간대를 확인했다는 실행자 입력이다. 도구는 계정별 잠금으로 벤치마크끼리 직렬화하며, Phase A 시작 시 기존 ARG·벤치마크 Unit이 활성 상태면 종료한다. Phase A는 자신의 이름과 설명이 대조된 임시 Unit만 정리하며, Phase B의 실행·정책·종료는 실제 제품 화면에서 수행한다.

모든 비교 조건에 논리 CPU, 워크로드, 프로세스 구성, 시간, 입력 간격, Chrome 창 상태를 동일하게 유지한다. 여유 있는 CPU가 있으면 수집기와 CDP 클라이언트는 실험 CPU 밖에서 동작한다. 다른 계정이나 WSL 호스트에서 유입된 부하도 결과와 함께 기록한다.

## Phase A 실행

실측 전 별도 경로에서 CPU Share와 App 유휴를 각각 Balanced 1회, 워밍업 1초·측정 3초로 예비 실행한다. 커널 가중치와 CPU 배치, 워커 종료 시각, cgroup 정리를 점검하고 두 시행의 `trial.json`을 확인한다. 예비 디렉터리는 이후 본 측정 집계 대상에서 제외한다.

```bash
mkdir -m 700 "$run/pilot"
python3 "$bench" phase-a share --cpu "$cpu" --warmup 1 --seconds 3 \
  --policies balanced --repeats 1 --seed 24 --exclusive --output "$run/pilot/share"
python3 "$bench" phase-a idle --cpu "$cpu" --warmup 1 --seconds 3 \
  --policies balanced --repeats 1 --seed 24 --exclusive --output "$run/pilot/idle"
```

예비 시행을 확인한 뒤 본 측정에 아래 명령을 사용한다. 반응성 본 측정은 `A-chrome-control` 명령이 성공하고 해당 시행의 최종 `trial.json`에서 `metrics.app_positive_control_pass=1`을 확인한 뒤 시작한다. 0이면 `metric_states.app_positive_control_pass.reason`과 시행 오류 기록을 확인한다.

```bash
# 실험 1 — 두 그룹의 C CPU-bound 워크로드
python3 "$bench" phase-a share --cpu "$cpu" --warmup 5 --seconds 30 \
  --policies equal-weight balanced app agent --repeats 3 --seed 24 \
  --exclusive --output "$run/A-share"

# 실험 4 — 같은 Agent 워크로드와 대기 중인 App
python3 "$bench" phase-a idle --cpu "$cpu" --warmup 5 --seconds 30 \
  --policies equal-weight balanced app agent --repeats 3 --seed 24 \
  --exclusive --output "$run/A-idle"

# 실험 2 검증 — Chrome 응답 지연의 150 ms 양성 대조
python3 "$bench" phase-a responsive --cpu "$cpu" --warmup 5 --seconds 30 \
  --chrome google-chrome --interval 0.8 --policies balanced --repeats 1 \
  --delay-ms 150 --exclusive --output "$run/A-chrome-control"

# 실험 2·3 — 동일 Chrome 클릭과 단일 GCC 컴파일 반복을 동시에 관측
python3 "$bench" phase-a responsive --cpu "$cpu" --warmup 5 --seconds 30 \
  --chrome google-chrome --interval 0.8 --policies equal-weight balanced app agent \
  --repeats 3 --seed 24 --exclusive --output "$run/A-responsive"
```

기본 시행은 정책당 3회, 워밍업 5초, 측정 30초다. 기본 입력 간격은 0.8초다. `--seed`로 정책의 최초 순서를 재현하며 매 반복에서 순서를 회전한다. 실제 실행 순서를 `schedule.json`에 기록한다. 양성 대조와 본 실험은 별도 결과 디렉터리에 남긴다. 시행 실패나 부분 결과는 `trial.json`에 남고 명령은 1을 반환한다. Unit 정리를 확인할 수 없으면 남은 예약 시행을 멈추고 `cleanup_errors`를 기록한다.

Phase A의 임시 부모 slice는 `StopWhenUnneeded=yes`로 시작한다. 준비용 서비스는 측정 slice 밖에서 두 워커 scope가 시작될 때까지 부모를 유지하고, 시작 완료 뒤 자연 종료한다. 워커 종료 후 systemd가 scope와 slice를 자동 수거한다. 수집기는 정상 완료 시 직접 자식 회수와 Unit·cgroup·추적 PID의 소멸을 하나의 10초 기한 안에서 확인한다. 오류 경로의 종료 신호는 실행 직후 확보한 직접 자식의 pidfd에만 전송한다. Chrome 데스크톱 scope와 잔류 프로세스는 조회하고, Unit 이름·object path 기반 정지 요청은 보내지 않는다. systemd 255의 `StopUnit`은 `InvocationID`를 조건으로 받지 않는다. [systemd 255의 StopUnit](https://github.com/systemd/systemd/blob/v255/src/core/dbus-manager.c) · [systemd scope 생명주기](https://www.freedesktop.org/software/systemd/man/latest/systemd.scope.html)

부모의 PID 또는 하위 cgroup 목록을 읽는 중 경로가 사라지면 Unit 상태와 cgroup을 다시 확인한다. 종료한 slice의 비활성 암시적 정의는 설정 파일·실행 ID·cgroup이 비어 있을 수 있다. 같은 이름의 다른 실행, 같은 경로의 다른 cgroup inode, 상태 조회 오류는 정리 미확인이다. 관련 scope 및 원래 PID가 남거나 기한 내 정리가 끝나지 않으면 `cleanup_errors`를 기록하고 후속 시행을 중단한다.

시작 도중 스냅샷을 얻기 전에 실패하면, 시작 요청 전에 등록한 준비 서비스·부모 slice와 격리 Chrome의 `app-ready.json`에서 식별한 Portal scope를 같은 10초 기한 안에서 읽기 전용으로 추적한다. 준비 서비스는 `slice-ready`에 PID, 시작 시각, `InvocationID`를 원자적으로 기록한다. 일치하는 Unit의 자동 수거를 기다리는 동안에도 관측한 `InvocationID`나 cgroup inode가 바뀌면 정리 오류로 처리한다. 초기화 결과의 `failed`와 자동 정리 결과는 별개다. `pidfd_open()`에 실패한 자식은 직접 자식으로 계속 회수 대상에 남으며, PID 숫자로 신호를 대신 보내지 않는다.

| 명령의 정책 | systemd 설정 및 예상 Agent / App 가중치 |
| --- | --- |
| `equal-weight` | CPU controller가 활성화된 동일 가중치 커널 대조군. 임시 형제 scope 둘에 커널 기본값 `100 / 100`을 명시하고 실제 값을 다시 읽는다. |
| `balanced` | `100 / 100` |
| `app` | `100 / 400` |
| `agent` | `400 / 100` |

세 프리셋은 `arg_policy_weights()`를 호출해 읽는다. 각 시행에서 `ControlGroup`과 PID 소속, 스레드 affinity, 같은 부모 아래의 경쟁 관계, `cpu.weight`, scope와 조상 `cpu.max`를 대조한다. CPU quota가 걸린 경우 시행 실패로 기록한다. Phase B에서는 정책이 적용되는 형제 slice의 가중치가 필수다. 하위 workload scope에 CPU controller 인터페이스 파일이 없을 때는 부재를 기록하고 scope의 `cpu.stat`과 조상 quota를 계속 읽는다. 실험 4는 `A-share`와 `A-idle`의 동일 정책별 Agent CPU%를 비교한다. [제품 정책 함수](../src/policy_manager.c) · [프리셋 도구](https://github.com/sys-arg/arg-ubuntu/blob/8c91a04f4f44387dcfa8190bc87115c9f91c6f40/tests/benchmark/presets.c) · [CPUWeight 구현 #14](https://github.com/sys-arg/arg-ubuntu/issues/14) · [systemd controller 활성화](https://www.freedesktop.org/software/systemd/man/255/systemd.resource-control.html) · [커널 cgroup v2 CPU 인터페이스](https://docs.kernel.org/admin-guide/cgroup-v2.html#cpu-interface-files)

### Chrome 양성 대조 재실행

이전 실제 시행은 `~/arg-benchmark-results/phase-a.QrnFp2jD`에 보관한다. 같은 계정의 다른 검증·고부하 작업이 없는 실제 WSLg Chrome 세션에서 아래 첫 명령으로 새 양성 대조를 실행한다. 새 `$retry/A-chrome-control/001-balanced/trial.json`에서 37/37 응답, P95 120ms 이상, `metrics.app_positive_control_pass=1`을 모두 확인한 뒤 두 번째 실행 명령으로 반응성 12회를 시작한다. 기존 `001` 및 `002`의 콘텐츠 해시는 새 시행과 다르므로 한 정책 집계로 합산하지 않는다.

```bash
cd /home/peter/arg-ubuntu-benchmark
export PYTHONDONTWRITEBYTECODE=1
retry=$(mktemp -d "$HOME/arg-benchmark-results/phase-a-cleanup.XXXXXXXX")
python3 tests/benchmark/benchmark.py phase-a responsive --cpu 2 --warmup 5 --seconds 30 \
  --chrome google-chrome --interval 0.8 --policies balanced --repeats 1 \
  --delay-ms 150 --exclusive --output "$retry/A-chrome-control"

# 새 양성 대조의 통과를 확인한 뒤 실행
python3 tests/benchmark/benchmark.py phase-a responsive --cpu 2 --warmup 5 --seconds 30 \
  --chrome google-chrome --interval 0.8 --policies equal-weight balanced app agent \
  --repeats 3 --seed 24 --exclusive --output "$retry/A-responsive"
```

## Phase B 실행

실제 통합 제품의 다중 CPU 벤치마크에는 [새 Phase B 수집기](#phase-b-실제-제품-수집기)를 사용한다. 아래 명령은 기존 단일 CPU 수집기의 인터페이스다.

### 실제 ARG 미사용 일반 실행

통합 빌드의 비교 기준 SHA를 `product_sha`에 넣는다. 같은 Linux 사용자, 동일 논리 CPU, 동일 WSLg·Chrome 창 상태, 워크로드와 시행 시간을 사용한다. ARG와 다른 성능·인수 작업을 종료한 시간대에 다음 명령을 실행한다. `ordinary`는 일반 하위 프로세스로 직접 실행하고 임시 systemd scope나 가중치를 생성·설정하지 않는다. 제품 비교에는 `ordinary`, `balanced`, `app`, `agent` 네 조건을 사용한다.

```bash
product_sha=$(git -C "$product_tree" rev-parse HEAD)
for experiment in share responsive idle; do
  for repeat in 1 2 3; do
    python3 "$bench" ordinary "$experiment" --cpu "$cpu" --warmup 5 --seconds 30 \
      --chrome google-chrome --interval 0.8 --product-revision "$product_sha" \
      --repeat "$repeat" --exclusive --output "$run/B-$experiment-ordinary-$repeat"
  done
done
```

일반 실행은 실행 터미널에서 상속한 cgroup과 조상 quota를 기록하고, 측정 전후 PID·시작 시각·소속 및 대표 스레드 affinity를 대조한다. 공유 cgroup 카운터에는 같은 cgroup의 다른 활동도 섞이므로 일반 실행에는 Agent/App 그룹별 Share와 활용률을 발행할 근거가 없다. 양쪽 조건을 대조할 때는 C 워커 자체의 `*_worker_cpu_percent`와 `*_worker_cpu_share_percent`, 검증된 Chrome 지연과 GCC 작업량을 사용한다. 그룹 CPU 통계와 Controller 오버헤드는 ARG 관리 조건의 관측값으로 제시한다. cgroup 계층, 터미널·xterm 배치, 다른 프로세스와 WSL 호스트 부하가 달라질 수 있다. 실제 일반 실행 조건을 재현하지 못한 경우 해당 조건을 미측정 또는 비교 불가로 기록한다.

### ARG 제품 실행

`dev`에 통합된 제품에서 실제 Run·Weight·Monitor, 관리 scope 및 PID를 먼저 확인한다. ARG의 실제 실행 경로에서 [준비된 벤치마크 실행기](https://github.com/sys-arg/arg-ubuntu/blob/8c91a04f4f44387dcfa8190bc87115c9f91c6f40/tests/benchmark/workload.py)를 안전하게 지정할 수 있는지는 A·C 담당자와 확인한다. `agent-launch`와 `app-launch`는 해당 측정의 합성 작업을 실행한다. Chrome 조건의 App 실행기는 격리된 프로필에서 실제 Chrome을 띄운다. 실험용 경로를 설정할 때 기존 Codex 및 Chrome 설치나 사용자 프로필을 바꾸지 않는다. [Controller 통합 #22](https://github.com/sys-arg/arg-ubuntu/issues/22) · [인수 검증 #23](https://github.com/sys-arg/arg-ubuntu/issues/23)

1. 같은 사용자와 환경에서 합의된 통합 SHA를 빌드한다. 인수 검증을 끝낸 시간대에 새 XDG 상태 디렉터리와 발표용 제품 실행 환경을 준비한다. 제품 소스 체크아웃의 절대 경로를 `product_tree`에 넣고 제품 터미널에서 아래 명령을 실행한다. 수집 명령은 벤치마크 저장소를 연 보조 터미널에서 실행하며 두 터미널이 같은 `run` 경로를 사용하도록 설정한다.

   ```bash
   product_sha=$(git -C "$product_tree" rev-parse HEAD)
   make -C "$product_tree" clean && make -C "$product_tree"
   arg_bin="$product_tree/arg"
   mkdir -m 700 "$run/B-state"
   XDG_STATE_HOME="$run/B-state" "$arg_bin"
   ```
2. 실험별로 아래와 같이 다음 시행의 새 작업 디렉터리를 만든다. `share`는 실험 1, `responsive`는 실험 2·3, `idle`은 실험 4다.

   ```bash
   policy=balanced  # balanced, app, agent
   repeat=1         # 1, 2, 3

   # 각 시행 직전에 해당하는 prepare 한 줄씩 실행한다.
   python3 "$bench" prepare share --cpu "$cpu" --warmup 5 --seconds 30 \
     --output "$run/B-share-$policy-$repeat"
   python3 "$bench" prepare responsive --cpu "$cpu" --warmup 5 --seconds 30 \
     --chrome google-chrome --interval 0.8 --output "$run/B-responsive-$policy-$repeat"
   python3 "$bench" prepare idle --cpu "$cpu" --warmup 5 --seconds 30 \
     --output "$run/B-idle-$policy-$repeat"

   experiment=share  # share, responsive, idle 중 Run으로 올릴 시행
   trial="$run/B-$experiment-$policy-$repeat"
   ```

3. 제품 Run에서 두 작업을 실행한다. Controller의 Running 정보와 실제 대표 PID·scope를 확인하고 현재 시행의 `agent-launch`와 `app-launch`에 해당하는지 대조한다. `Weight`에서 시험 정책을 제출하고 `Applied`를 확인한다. `Monitor`의 같은 화면 모드, 예를 들어 `All Groups`를 유지하고 Running·Monitored 값이나 표시 불가 사유를 기록한다. Chrome 실험은 로컬 시험 페이지가 보이는 창을 확인한다.
4. 아래의 소문자 변수는 #23 절차로 관측한 값을 사용한다. `product_sha`는 빌드한 통합 커밋이고 `arg_bin`은 현재 Controller가 실행한 절대 경로다. 같은 정책과 횟수에서 새 디렉터리를 사용한다. 시험 후 실제 ARG의 상태와 종료 경로를 확인하고 필요하면 제품 Stop을 사용한다.

   ```bash
   python3 "$bench" observe --exclusive --workspace "$trial" \
     --policy "$policy" --repeat "$repeat" --controller-pid "$controller_pid" \
     --arg-bin "$arg_bin" --product-revision "$product_sha" \
     --agent-scope "$agent_scope" --agent-pid "$agent_pid" \
     --app-scope "$app_scope" --app-pid "$app_pid" \
     --monitor-state available --monitor-note "$monitor_observation" \
     --run-evidence "$run_weight_observation"
   ```

5. 각 실험의 1~3회차 정책 순서는 각각 `balanced app agent`, `app agent balanced`, `agent balanced app`으로 진행한다. 제품 수준의 비교군은 아래 `ordinary` 명령으로 별도 수집한다. Phase A의 `equal-weight`는 커널 결과에만 사용한다. 실제 Codex CLI를 추가로 쓸 경우 개발 세션과 격리한 별도 기록에 CLI·모델·작업·외부 응답 상태를 적는다. 이번 수집기의 Agent 지표는 합성 C 연산과 로컬 컴파일을 대상으로 한다.

실험 5의 관리 중 표본은 `observe`에서 함께 얻는다. 전용 터미널에서 같은 제품 바이너리와 Monitor 화면을 열어 둔 상태로 관리 프로그램이 0개인지 확인하고, 같은 측정 길이로 유휴 Controller 기준을 수집한다. 화면이 워밍업 또는 관측 불가 상태면 각각 `warming-up`, `unavailable`로 적고 관찰 근거를 남긴다.

```bash
for repeat in 1 2 3; do
  python3 "$bench" overhead --exclusive --output "$run/B-overhead-idle-$repeat" \
    --warmup 5 --seconds 30 --repeat "$repeat" \
    --controller-pid "$controller_pid" --arg-bin "$arg_bin" \
    --product-revision "$product_sha" --monitor-state available \
    --monitor-note "$idle_monitor_observation" || break
done
```

제품 실측에 앞서 A 담당자에게 동일 논리 CPU 조건에서 격리 실행기를 연결할 수 있는 Run 경로, 대표 PID와 scope 식별 방법, Chrome이 다른 scope로 이동할 경우의 제품 재편입 상태 확인을 요청한다. C 담당자에게는 Run·Weight·Monitor가 연결된 빌드 SHA, Running/Applied/Monitor 및 종료 확인 경로, #23 인수 검증과 겹치지 않는 측정 시간대를 요청한다. #12 사용 일정도 확인한 뒤 12월 5일 첫 세션에서 `share`를 우선 반복하고 Chrome 양성 대조 통과 후 `responsive`, 이어서 `idle`과 유휴 Controller를 수집한다.

## 반복 횟수와 예상 소요 시간

아래 시간은 기본 설정으로 계산한 계획값이다. 일반 시행은 시작 준비 0.5초, 워밍업 5초, 측정 30초, 사후 점검과 종료 유예 5초로 최소 약 40.5초가 잡힌다. systemd 생성·정리, Chrome 기동과 GCC 마지막 작업 종료 및 제품 UI 조작 시간은 별도다.

| 실험 | 기본 시행 | 명령당 예상 시간 |
| --- | --- | --- |
| A · 1 CPU Share | 4조건 × 3회 | 측정 창과 유예 8분 6초, 준비·정리 포함 약 9–10분 |
| A · 2 Chrome 양성 대조 | Balanced 1회 | 최소 약 41초, Chrome 기동 포함 약 1–2분 |
| A · 2·3 반응성·컴파일 | 4조건 × 3회 | 최소 8분 6초, Chrome과 작업 종료 포함 약 10–15분 |
| A · 4 App 유휴 | 4조건 × 3회 | 최소 8분 6초, 준비·정리 포함 약 9–10분 |
| B · 1, 2·3, 4 일반 실행 | 실험별 1조건 × 3회 | 실험별 최소 약 2분 2초, Chrome 기동 및 정리 시간 별도 |
| B · 1, 2·3, 4 ARG | 실험별 3조건 × 3회 | 실험별 최소 약 6분 5초, 제품 조작 포함 약 10–15분. 관리 중 Controller 표본 동시 수집 |
| B · 5 유휴 Controller | 3회 | 최대 부하를 가하지 않는 5초 워밍업과 30초 수집씩 총 약 1분 45초 |

## 원시값과 그래프

```bash
python3 "$bench" summarize \
  "$run/A-share" "$run/A-idle" "$run/A-chrome-control" "$run/A-responsive" \
  --output "$run/csv"
```

다음 경로는 사용자가 선택한 결과 디렉터리 내부에 생성된다. 전체 시행과 실패를 보존한다. CSV의 빈 값은 계산 가능한 관측치가 없음을 뜻한다.

| 파일 | 내용과 그래프 키 |
| --- | --- |
| `schedule.json`, `trial.json` | 실행 순서, 설정·환경, PID/start time·스레드 소속, Unit 및 그룹 inode·가중치·CPU quota, 측정 전후 `cpu.stat`, 상태·오류 |
| `agent-spin.json`, `app-spin.json` | 시행별 C 배치·CPU 시간·checksum |
| `app-responses.jsonl`, `responses.csv` | 입력 계획·CDP 전송 시각, DOM 이벤트·RAF 완료 시각, 프레임 간격, 응답 상태 |
| `agent-jobs.jsonl`, `jobs.csv` | 단일 GCC 컴파일 시작·완료 시각 및 상태 |
| `trials.csv` | 시행별 관측값·기술 통계와 전체 시행 상태 확인용. 비교가 불가능한 시행의 값도 포함 |
| `controller.csv` | `/proc/PID/stat`의 시행별 CPU tick·RSS 표본 |
| `metric_validity.csv` | 시행과 지표별 값, 수집 여부, 유효성, 비교 가능 여부와 이유 |
| `data_errors.csv` | 손상된 파일과 줄 번호, 오류 유형, 제외 범위와 이유 |
| `summary.csv` | 정책·버전·측정 설정별 비교 가능 시행 수 `n`, 제외 수와 사유, 평균과 표본 표준편차 |

정책 비교 그래프는 `summary.csv`에서 같은 Phase, 버전, 실험 및 측정 설정의 행을 사용한다. CPU Share는 `*_observed_share_percent`, 반응성은 `app_mean_ms`와 `app_p95_ms`, Agent 작업량은 `agent_jobs_per_s`와 `agent_mean_job_ms`, 경합과 App 유휴의 활용률은 `agent_cpu_percent`를 사용한다. Controller 오버헤드는 `controller_cpu_percent`와 `controller_rss_mean_mib` 또는 `controller_rss_peak_mib`를 `controller_mode`별로 본다. 시행별 점을 그릴 때는 `metric_validity.csv`의 해당 지표에서 `comparable=True`인 행만 비교 그래프에 넣는다. 비교 불가 시행은 별도로 표시하고, 정책별 유효 시행 수 `n`, 제외 수·사유, Chrome 누락률과 실패율을 함께 보고한다. 실패율은 `app_failed / app_expected`다. 비교하는 조건 중 `n=0`인 조건이 있으면 해당 성능 개선율은 표시하지 않는다.

### 지표와 분모

- 그룹별 CPU 시간 증가량은 `종료 usage_usec − 시작 usage_usec`다. 같은 cgroup inode의 유효한 카운터 두 개를 사용한다. 읽기 시점은 각 `cpu.stat` 읽기 전후의 단조 시계 중간값이다. 그룹과 Phase B scope의 두 경계 읽기는 각각 `min(250 ms, 측정 시간의 10%)` 안에 들어와야 한다. 파일은 순차로 읽으므로 같은 경계를 목표로 해도 그룹별 시각에는 작은 차이가 있다.
- 그룹별 CPU 활용률은 `100 × 그룹 증가량(µs) ÷ 그룹별 경과 시간(µs)`다. 논리 CPU 한 개가 100%다. 관측 CPU Share는 `100 × 그룹 증가량 ÷ (Agent 증가량 + App 증가량)`이고, 두 그룹의 증가량 합이 0이면 빈 값이다. 예를 들어 3초 동안 Agent가 2.7초, App이 0초를 사용한 검증 입력의 Agent 활용률은 90%, Agent Share는 100%다.
- 이론 Share는 `100 × 해당 그룹 cpu.weight ÷ (Agent cpu.weight + App cpu.weight)`다. 독립·관리 `share`의 비교에는 같은 CPU와 소속을 확인하고 양쪽 C 워커가 워밍업부터 종료 경계까지 완료됐다는 증거가 필요하다. 동일 길이로 나눈 5개 구간 각각에서 두 워커가 최소 한 배치씩 완료하고 각자의 프로세스 CPU 시간이 증가해야 한다. 그룹 카운터가 있는 조건에서는 각 그룹 증가량도 양수여야 한다. 두 워커의 CPU 시간 합계가 측정창의 85% 이상이어야 한다. 기준을 만족하지 못한 시행의 카운터·배치·계산값은 진단용이며 Share와 처리량 비교에서 제외된다. 이 조건은 지속 경합의 관측 기준이며 스케줄러의 모든 순간을 재현하는 추적은 아니다. App이 의도적으로 대기하는 `idle`에는 동일 경합 조건을 적용하지 않는다.
- 컴파일 처리량은 측정 구간 안에서 시작과 완료가 모두 기록된 성공 작업 수를 측정 초로 나눈다. 완결 작업의 경과 시간 평균과 경계에 걸친 작업·실패 건수를 함께 기록한다. C 연산도 구간에 완전히 포함된 배치만 센다.
- Controller CPU 시간은 해당 프로세스의 `(utime + stime)` 증가 tick을 `CLK_TCK`로 나눈다. CPU 활용률은 `100 × CPU 시간(초) ÷ /proc/PID/stat 관측 중간값 사이의 경과 시간(초)`다. RSS는 해당 프로세스의 `rss 페이지 수 × 시스템 페이지 크기`이며, 경계 및 약 1초 간격으로 관측한 값의 산술평균과 최댓값을 MiB로 표시한다. 화면 관측값은 `trial.json`에 기록한다. Monitor 대조에는 제품 scope의 `*_scope_usage_usec`와 `*_scope_memory_mib`를 사용하고, 표시 지연이나 카운터 읽기 시차를 고려한다.

### Chrome 응답 구간과 누락

Chrome 프로브는 수집기와 공유하는 20초 단조 시계 마감 안에서 격리 프로필의 DevTools 포트 파일, 로컬 URL과 일치하는 페이지 대상, WebSocket 연결 및 `Page.bringToFront`를 확인한다. 이어서 페이지 URL, `document.readyState === 'complete'`, 실제 `visibilityState`와 `document.hidden`, `window.arm` 함수, 버튼 표시와 클릭 지점의 DOM 히트 테스트를 확인한다. 조건이 준비되는 동안 100ms 간격으로 상태를 다시 확인하며, CDP 연결·전송·응답도 같은 마감으로 제한한다. `probe-readiness.json`은 마지막 관측값과 실패 단계를 남긴다. 준비에 실패한 경우 `probe.log`와 읽을 수 있는 관측값을 `trial.json`에서도 확인할 수 있다. 준비가 확인된 뒤에만 `probe-ready.json`을 만들며, 이 대기는 워밍업 및 측정창 전에 끝난다. [CDP 전경 전환](https://chromedevtools.github.io/devtools-protocol/tot/Page/#method-bringToFront) · [HTML 페이지 가시성](https://html.spec.whatwg.org/multipage/dom.html#page-visibility)

준비 파일은 임시 파일에서 원자적으로 발행한다. 수집기는 두 파일의 완료 시각이 일치하고 `완료 ≤ 발행 ≤ 수락 < 마감`을 충족할 때만 `trial.json`의 `probe_timing`에 성공 시각을 저장한다. 마감 전에 확인하지 못하면 측정창을 만들지 않는다. 수집기는 프로브가 종료한 뒤 `probe-readiness.json`을 최종 `failed`로 저장하며, 마지막 단계·페이지 관측값·기존 실패 사유를 보존한다.

Phase A의 Chrome 반응성 시행에서는 사용자 systemd가 실행한 두 형제 scope를 유지한다. Chrome이 Portal 초기화 과정에서 메인 PID를 자체 데스크톱 scope로 옮기면 App 런처, 시작 시각, 격리 프로필, 출발·도착 Unit 및 실제 `cgroup.procs`가 일치하는 경우에 한해 `AttachProcessesToUnit`으로 전용 App scope에 재편입한다. WSLg에서 넓은 CPU mask를 사용한 GPU 보조 스레드가 관측되어, 검증된 Chrome 프로세스 트리의 스레드 affinity를 지정한 CPU로 맞춘 뒤 기존 검사로 확인한다. 워밍업 예약 전과 측정 시작·종료 및 약 1초 간격으로 Chrome 메인과 살아 있는 하위 프로세스의 소속·affinity를 점검한다. 구간 중 이탈이 관측되면 영향을 받은 지표를 비교에서 제외한다. 샘플 사이에 이동했다가 복귀한 경우는 이 검사로 확인할 수 없다. [Chromium 158의 Portal scope 생성](https://raw.githubusercontent.com/chromium/chromium/158.0.8127.88/components/dbus/xdg/systemd.cc) · [systemd 255의 프로세스 재편입](https://raw.githubusercontent.com/systemd/systemd/v255/src/core/dbus-unit.c)

Phase B에서는 ARG가 소유하는 scope와 프로세스를 읽어 검증한다. 실제 제품 Run의 메인 PID·소속 확인은 #17, Controller의 Running·오류 연동은 #22의 책임이다. 제품이 실행한 Chrome도 이탈하면 #20의 조건부 MVP 작업이 적용된다. Phase A에서 확인한 재편입 경로는 제품 실행 결과와 별도로 기록한다. [#17](https://github.com/sys-arg/arg-ubuntu/issues/17) · [#22](https://github.com/sys-arg/arg-ubuntu/issues/22) · [#20](https://github.com/sys-arg/arg-ubuntu/issues/20)

수집기가 CDP로 `mousePressed`와 `mouseReleased`를 보낸다. 주 지표는 브라우저가 만든 DOM `click`의 `event.timeStamp`부터, 이벤트 처리를 통해 로컬 페이지 상태를 갱신한 뒤 다음 `requestAnimationFrame` 콜백에서 읽은 `performance.now()`까지다. 두 값 모두 페이지 시계의 밀리초다. 이 구간에는 해당 DOM 이벤트의 처리 대기와 핸들러, 프레임 콜백까지의 대기가 들어간다. 물리 마우스·OS 입력 경로, CDP 입력 전송부터 DOM 이벤트 생성까지의 앞 구간, 콜백 뒤 렌더링·합성·디스플레이 표시까지의 뒷 구간은 사용자 종단 간 응답 시간에 별도로 기여한다. 호스트의 dispatch 시작·완료 및 응답 확인 시점은 단조 시계로 별도 기록한다. [CDP 입력](https://chromedevtools.github.io/devtools-protocol/tot/Input/#method-dispatchMouseEvent) · [HTML 애니메이션 프레임](https://html.spec.whatwg.org/multipage/imagebitmap-and-animations.html#animation-frames)

모든 CDP 요청의 입력·전송·응답은 슬롯의 단조 시계 마감으로 제한한다. 준비가 마감을 넘으면 새 클릭을 보내지 않는다. press를 시작한 뒤 브라우저 전달이 불확실하면 마감 뒤 release나 다음 클릭을 보내지 않고, 측정 프로세스가 자기 격리 Chrome을 닫도록 신호를 남긴다. 해당 시행의 Chrome 지연은 비교 불가다. 클라이언트 측 마감과 CDP 응답은 브라우저 이벤트의 실제 전달 시각을 완전히 보장할 수 없으므로, 이미 전송된 입력의 영향이 불확실한 경우 시행을 보수적으로 제외한다.

기본 30초·0.8초 간격은 측정 슬롯 37개다. 워밍업 표본은 원시값에 남긴다. 측정 슬롯에서 제때 응답을 확인한 성공 표본의 산술평균과 nearest-rank `ceil(0.95 × n)`을 계산한다. 실행했으나 슬롯 마감까지 응답 확인이 없거나 시도 자체가 빠진 경우 `missing`, CDP·처리 오류는 `failed`다. `성공 + 실패 + 누락 = 계획 슬롯 수`가 성립하며, 중복 슬롯과 비정상 지연은 시행 오류로 남긴다. 느린 응답은 마감 때문에 누락될 수 있으므로 평균·P95를 누락률과 함께 읽는다. 프레임 간격은 보조 지표다.

Chrome 지연의 비교 유효성 기준은 실측 전에 코드에 **계획 슬롯 중 성공 99% 이상**으로 고정했다. 기본 37개 슬롯에서는 전부 성공해야 한다. 누락률은 `누락 수 ÷ 예정 수`이며 실패 건수는 별도 열로 남긴다. 기준 미달에서도 성공 표본만의 평균과 P95는 기술 통계로 보존한다. 37개 중 1개가 5ms인 시행에는 비교 평균과 개선율을 적용할 근거가 없다. 누락 슬롯은 임의 지연값으로 채우지 않는다.

기본 150ms 양성 대조는 계획된 37개 응답 모두 성공, P95 120ms 이상, 전 구간 필수 부하 유지, 시행 상태 `ok`, 비교 가능한 P95, 시작·종료 정책과 벤치마크 입력 검증 통과를 함께 요구한다. 지연 설정이 더 크면 P95는 주입 시간의 80% 기준도 충족해야 한다. 플래그는 완료·복구·정리 판정 뒤에 기록되며 실패 사유는 지표 상태와 `incidents`에 남는다. 예를 들어 37개 응답이 모두 150ms여도 App이 측정창 끝 전에 중단되면 P95는 기술 통계로 보존되고 양성 대조 결과는 0이다. 재집계에서 원시 응답 손상으로 P95의 비교 가능 여부가 바뀌면 내보낸 성공 플래그도 다시 판정한다.

### 지표별 유효성과 버전

`trial.json`의 `status`는 시행 전체 상태다. `metrics`는 관측값이며, `metric_states`는 각 값의 수집·유효·비교 가능 여부를 기록한다. `incidents`에는 실패 시각, 측정창 전·중·후 구분과 영향 범위를 기록한다. Agent와 App의 종료 기록은 GCC 작업 로그와 별도로 읽는다. 마지막 Chrome 슬롯을 마쳤더라도 워커가 측정창 끝 전에 종료되면 영향을 받은 CPU·반응성·작업량 등은 기술 통계로 보존하고 비교에서 제외한다. 종료 시각이 없거나 브라우저의 마지막 생존 확인과 종료 감지 사이에 측정창 끝이 있어 부하 지속을 확인할 수 없는 경우도 사유를 기록하고 제외한다. 종료가 측정창 끝 또는 그 이후로 확인되면 독립적으로 검증된 지표를 유지한다. GCC 로그가 손상되면 자체 작업량의 신뢰 여부를 별도로 표시한다. 의도적으로 대기하는 App은 `idle`의 정상 조건이다.

`measurement_checks`에는 시작·종료 측정 조건과 입력 검증의 상태를 별도로 기록한다. 예를 들어 종료 관측값이 존재해도 App 가중치가 100에서 400으로 바뀌었다면 종료 검증은 실패다. 복구 경로가 원시 로그에서 계산한 Chrome P95나 GCC 처리량도 원래 정책의 비교에서 제외되며 기술 통계는 보존된다. 정책·환경이 검증됐을 때 개별 지표의 수집 오류는 해당 지표의 유효성에 반영한다.

수집 시 벤치마크 Git SHA, 실제 사용 코드의 파일별 SHA-256·통합 해시와 작업 트리의 변경·미추적 목록을 남긴다. `prepare`에서는 생성된 C 작업·바이너리, 실행기와 설정 파일의 해시도 보존하고 실행 전후 대조한다. Phase B는 제품 Git SHA를 기록하고, Controller를 관측한 시행에는 실제 제품 바이너리 SHA-256을 남긴다. 일반 실행에서 제품 SHA는 비교 기준을 식별한다. 집계 키에는 Phase·정책·환경·설정·제품 및 벤치마크 버전이 모두 들어간다. 같은 HEAD의 다른 미커밋 코드나 설정을 사용한 시행은 별도 집계된다. 콘텐츠 해시가 없는 이전 기록은 기술 통계를 조회할 수 있다.

Chrome 재집계 시 예정 슬롯과 시각, 표본 ID, 중복 여부를 재검증하고, 다시 계산한 표본 수와 응답 통계가 수집 기록과 일치하는지 확인한다. 수집과 재집계 모두 99% 기준을 적용한다. 중복·범위 밖·잘못된 행은 성공 표본에 더하지 않으며 해당 Chrome 비교를 제외한다. 잘못된 UTF-8, 잘린 JSONL, 손상된 `trial.json` 및 잘못된 형식은 `data_errors.csv`에 파일·행 위치와 유형을 남긴다. 독립 정상 시행과 읽을 수 있는 원시 행은 계속 내보내고 원본은 보존한다. `$run`은 기본 명령에서 `/tmp`에 있으므로 공유할 결과는 원시 시행 디렉터리와 `csv/`를 함께 보관한다.

## 측정 도구 검증 이력

- 고정 HEAD를 임시 트리로 풀어 `pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c`와 `make clean && make`를 통과했다. 샌드박스의 State I/O 초기화 제한으로 중단된 `make -f tests/Makefile test`는 일반 사용자 권한에서 재실행해 C 실행 파일 11개, Python PTY 테스트 24개, `./arg --help`가 통과했다.
- `PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tests/benchmark -v`에서 기존 75개와 초기화 실패 정리 회귀 7개가 통과했다. GCC `-fanalyzer -Wall -Wextra -Werror`, ASan·UBSan·LeakSanitizer, Python·JavaScript·Bash 구문 검사도 통과했다. 일반 사용자 `preflight`로 systemd CPU controller와 허용 CPU 2를 확인했다. [변경 기록](PR56.md)
- 12월 4일 02:17 KST, `A-chrome-control/001-balanced`의 Chrome은 DevTools를 열었고 프로브는 `window.arm`과 `document.hidden`의 결합 검사에서 종료됐다. 당시 어느 조건이 충족되지 않았는지는 로그에 남지 않았다. 같은 WSLg 환경에서 격리한 진단은 전경 요청 전후 `complete`·`visible`, `hidden=false`, `arm=function`, 버튼 표시를 확인했다. 더 이른 접속에서는 포트 파일이 생성 직후 비어 있는 경우를 관찰했다. 원래 가시성·함수 확인 실패는 재현되지 않았다.
- 후속 WSLg 진단에서 Chrome PID 208104가 스스로 `StartTransientUnit`을 요청했고 `PIDs`에는 메인 PID 하나가 있었다. 같은 PID가 임시 App scope에서 `app.slice/app-com.google.Chrome-208104.scope`로 옮겨갈 때 렌더러와 GPU는 원래 scope에 남았다. 수정된 경로에서는 메인 PID 210077, GPU 210123, CDP에 보고된 렌더러 6개와 Network·Storage 프로세스를 실제 App `cgroup.procs` 및 CPU 2로 대조했다. 두 scope는 공통 부모 아래에 있었고 각각 `cpu.weight=100`, `cpu.max=max 100000`이었다. 준비 시작부터 완료·발행·수락까지 각각 약 777ms·777ms·805ms였고 페이지는 `complete`·`visible`이었다. 재편입을 건너뛴 대조는 실제 scope 검사에서 중단됐다. 두 실행의 격리 Chrome과 임시 Unit은 정리됐고 측정창·클릭·GCC 작업 로그는 생성되지 않았다.
- `phase-a.QrnFp2jD/A-responsive/002-equal-weight`의 Chrome 37/37, 평균 10.7297ms, P95 18.6ms, GCC 39개와 1.3 jobs/s, 측정 검증 및 비교 가능 지표 22개를 확인했다. 기록의 `partial`과 정리 오류를 보존했다. 실제 WSLg 정리 진단은 App scope가 조회 뒤 제거되는 경우와 조회 전에 이미 사라진 경우를 통과했다. 두 진단에서는 측정창을 만들지 않았다.
- 두 번째 정리 검증의 WSLg 원시 증거와 저널은 `~/arg-benchmark-results/cleanup-review2.lSEy0xwp`에 보존했다. 정상 종료 및 초기화 실패 경로에서 Chrome과 두 scope·부모 slice가 정리됐다. 의도적으로 남긴 Agent는 10초 타임아웃에서 PID와 cgroup이 보고됐고, 진단용 해제 파일을 만든 뒤 자동 종료됐다. 측정창·클릭·GCC 표본은 생성하지 않았다.
- 새 WSLg 초기화 실패 진단의 원시 증거와 저널은 `~/arg-benchmark-results/cleanup-init-review.OZHetGrQ`에 보존했다. 준비 대기 인계 실패는 주입 후 0.09초에 준비 서비스와 부모가 사라진 것을 확인했다. Chrome 재편입 전 실패는 0.22초에 Portal scope·App cgroup과 기존 Chrome PID 종료를 확인했다. 두 시행은 원래 초기화 오류와 `failed`를 유지했고 측정창·클릭·GCC 표본은 없었다.
- `phase-a.QrnFp2jD`의 파일 1,485개와 심볼릭 링크 9개가 수정 전후 일치했다. 기존 CPU Share·idle 데이터를 새 경로에 재집계한 CSV 7개도 바이트 단위로 일치해 기존 CPU 결과를 재사용할 수 있다. 원본 실행 해시는 `7c9ace9730100cd460f9e69d4f731580e64324fa4dc19ea90b605064aba6bd04`, 직전 코드는 `4b23f2f69b4646f9dfee5132c7addce820c4667c8b2b367dae9b52bc703c8e27`, 정리 수정 직후 코드는 `d751a0f49dee7a8128a69d396555d8daba6f680aba2d62645ae68f018fb84d24`다. 같은 해시의 후속 Chrome 실측은 다음 절에 기록했다.

## Phase A 실측 결과

### 목적, 환경 및 데이터 출처

같은 논리 CPU에서 경쟁하는 Linux cgroup v2 형제 scope에 `CPUWeight`가 CPU 시간을 어떻게 배분하는지 확인했다. App이 유휴일 때 Agent의 CPU 활용률과, Chrome 입력과 GCC 작업이 겹치는 로컬 작업에서의 반응성·처리량도 각각 관측했다.

Ubuntu 24.04.4 LTS WSL2/WSLg, x86_64, 일반 사용자, 커널 `6.18.33.2-microsoft-standard-WSL2`, systemd `255.4-1ubuntu8.19`, GCC 13.3.0, Google Chrome 158.0.8127.88 환경의 기록을 사용했다. 논리 CPU 2에 두 워크로드를 배치했다. 모든 시행에서 워밍업은 5초, 측정은 30초였다. 대조군을 포함해 각 정책을 3회 실행했으며 실행 순서는 앞의 실행 절차대로 시드 24로 정했다. `share`는 같은 CPU에서 C 워커 두 개를 경합시켰고, `idle`은 같은 Agent 워커를 실행하며 App을 대기시켰다. `responsive`는 실제 Chrome의 격리 프로필에서 로컬 페이지에 0.8초마다 CDP 입력을 보내면서 GCC 컴파일을 반복했다.

| 공식 자료 | 선택한 하위 경로 | 벤치마크 콘텐츠 SHA-256 |
| --- | --- | --- |
| `/home/peter/arg-benchmark-results/phase-a.QrnFp2jD` | `A-share`, `A-idle`, `csv-cpu` | `7c9ace9730100cd460f9e69d4f731580e64324fa4dc19ea90b605064aba6bd04` |
| `/home/peter/arg-benchmark-results/phase-a-responsive.FTsVpwxC` | `A-responsive`, 별도 `A-chrome-control`, `csv-responsive` | `d751a0f49dee7a8128a69d396555d8daba6f680aba2d62645ae68f018fb84d24` |

두 자료의 벤치마크 기준 HEAD는 `fdd3ba961dfa5d77ce5485c90f39e316d7f941b4`다. CPU Share·idle은 2026년 12월 4일 오후 KST, 최신 Chrome 양성 대조와 본 측정은 12월 5일 새벽 KST에 기록됐다. 아래 그림은 각 실험의 콘텐츠 해시를 따로 유지한다. 이전 CPU 자료의 `pilot` 2회, 과거 Chrome 양성 대조(P95 160.80 ms)와 중단된 반응성 시행은 공식 본 측정 집계에서 제외했다. 이전 `002-equal-weight`의 `partial` 기록을 보존했다.

| 정책 | 관측된 Agent / App `cpu.weight` | 지속 경합 이론 Share (Agent / App) |
| --- | ---: | ---: |
| Equal Weight | 100 / 100 | 50% / 50% |
| Balanced | 100 / 100 | 50% / 50% |
| Weight to App | 100 / 400 | 20% / 80% |
| Weight to Agent | 400 / 100 | 80% / 20% |

Equal Weight는 두 임시 scope에 같은 가중치를 적용한 커널 대조군이다. 일반적인 ARG 미사용 실행은 Phase B에서 별도의 비교 조건으로 다룬다. 측정 전후 기록에서 두 그룹이 같은 부모 아래에 있고, 위 가중치 및 `cpu.max=max 100000`이 유지됨을 확인했다.

### 유효성 및 집계

| 구분 | `ok` / 전체 시행 | Chrome 성공 / 예정 | Chrome 실패 / 누락 | GCC 창 내부 완료 | GCC 실패 | GCC 경계 작업 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| CPU Share | 12 / 12 | — | — | — | — | — |
| Idle | 12 / 12 | — | — | — | — | — |
| Chrome·GCC 본 측정 | 12 / 12 | 444 / 444 | 0 / 0 | 480 | 0 | 24 |
| Chrome 양성 대조 | 1 / 1 | 37 / 37 | 0 / 0 | 36 | 0 | 2 |

본 측정의 정책별 유효 반복은 각 실험에서 3회다. 원시 `trial.json`에서 시작·종료·환경 모두 `passed` 및 `worker_window_verified=true`였다. `metric_validity.csv`의 CPU Share·idle 지표 행 396개와 Chrome·GCC·양성 대조 지표 행 287개가 모두 `collected=True`, `valid=True`, `comparable=True`였고 제외는 0건이었다. `data_errors.csv`는 두 자료 모두 헤더만 있었다. 원시 카운터와 Chrome·GCC 로그로 값을 다시 계산했고 양쪽 기존 CSV 7개씩을 새 임시 경로에 재생성해 바이트 단위로 대조했다. Chrome 실패율과 누락률은 각각 0%다. 창 시작이나 끝에 걸친 GCC 작업은 별도 집계하고 처리량 및 완료 시간 평균에서 제외했다.

그림과 표는 **시행별 지표의 산술평균 ± 시행 간 표본 표준편차(SD)**다. CPU Share의 분모는 두 그룹의 `cpu.stat usage_usec` 증가량 합이며, CPU 활용률의 분모는 해당 그룹의 실제 샘플 경과 시간이다. Chrome P95는 각 시행의 정렬된 37개 성공 표본에서 36번째 값을 구한 뒤 세 시행의 P95를 평균했다. 444개를 합친 P95와는 집계 단위가 다르다. GCC 처리량은 창 내부 성공 작업 수를 30초로 나눴고, 완료 시간 평균은 해당 성공 작업의 경과 시간으로 계산했다. 표의 변화율은 반올림 전 시행 평균으로 `100 × (정책 평균 − Balanced 평균) ÷ Balanced 평균`을 계산했다. 세부 분모와 무효화 규칙은 [지표와 분모](#지표와-분모) 및 [Chrome 응답 구간과 누락](#chrome-응답-구간과-누락)을 따른다.

### 지속 경합 CPU Share와 App 유휴 활용

| 정책 | 경합 Agent Share (%) | 경합 App Share (%) | 경합 Agent 활용률 (%) | App 유휴 시 Agent 활용률 (%) | 유휴 활용률 변화 vs Balanced |
| --- | ---: | ---: | ---: | ---: | ---: |
| Equal Weight | 49.9989 ± 0.0071 | 50.0011 ± 0.0071 | 48.192 ± 0.069 | 96.131 ± 0.090 | −0.04% |
| Balanced | 49.9936 ± 0.0067 | 50.0064 ± 0.0067 | 48.143 ± 0.088 | 96.174 ± 0.115 | 기준 |
| Weight to App | 20.0013 ± 0.0037 | 79.9987 ± 0.0037 | 19.252 ± 0.020 | 96.304 ± 0.025 | +0.14% |
| Weight to Agent | 79.9953 ± 0.0030 | 20.0047 ± 0.0030 | 77.064 ± 0.129 | 96.258 ± 0.040 | +0.09% |

지속 경합에서 관측 정책 평균은 이론 Share에 최대 0.0064%p 이내로 접근했다. Balanced 대비 Agent Share는 Equal Weight에서 +0.0052%p, Weight to App에서 −29.9923%p, Weight to Agent에서 +30.0017%p 변했다. App이 유휴일 때 모든 시행에서 App 기록 증가량은 0 µs였다. Agent는 관측된 두 그룹 CPU 시간에서 100%를 차지했고, 논리 CPU 한 개의 경과 시간 기준으로는 정책별 약 96.1–96.3%를 사용했다. Weight to App에서 Agent 활용률이 경합 시 19.25%, App 유휴 시 96.30%인 결과는 이 조건에서 상대 가중치가 고정 사용량 상한으로 작동하지 않았음을 보여준다. `CPUWeight`는 경쟁 시 배분 우선순위이며 `CPUQuota`는 실행 시간 제한이다.

### Chrome 응답성 및 GCC 작업량

| 정책 | Chrome 평균 (ms) | Chrome P95 (ms) | GCC 처리량 (jobs/s) | 평균 GCC 완료 시간 (ms) | 관측 Share Agent / App (%) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Equal Weight | 9.007 ± 1.675 | 16.800 ± 0.819 | 1.333 ± 0.000 | 725.35 ± 6.09 | 93.507 ± 0.136 / 6.493 ± 0.136 |
| Balanced | 9.070 ± 1.364 | 17.467 ± 1.553 | 1.333 ± 0.033 | 734.78 ± 17.87 | 93.164 ± 0.588 / 6.836 ± 0.588 |
| Weight to App | 9.113 ± 1.015 | 16.367 ± 0.681 | 1.333 ± 0.000 | 729.67 ± 10.53 | 93.463 ± 0.341 / 6.537 ± 0.341 |
| Weight to Agent | 9.768 ± 1.060 | 23.200 ± 4.828 | 1.333 ± 0.000 | 736.47 ± 6.69 | 93.394 ± 0.472 / 6.606 ± 0.472 |

| 정책 | Chrome 평균 변화 | Chrome P95 변화 | GCC 처리량 변화 | GCC 완료 시간 변화 |
| --- | ---: | ---: | ---: | ---: |
| Equal Weight | −0.70% | −3.82% | 0.00% | −1.28% |
| Balanced | 기준 | 기준 | 기준 | 기준 |
| Weight to App | +0.47% | −6.30% | 0.00% | −0.70% |
| Weight to Agent | +7.69% | +32.82% | 0.00% | +0.23% |

Weight to App의 P95는 Balanced보다 1.10 ms, Weight to Agent보다 6.83 ms 낮았다(각각 −6.30%, −29.45%). 같은 Weight to App의 평균은 Balanced보다 0.04 ms 높았으며, 평균과 P95의 관측 방향이 달랐다. 정책 네 개의 GCC 완료 수는 각각 평균 40개였고 처리량 평균은 모두 1.333 jobs/s였다. 완료 시간의 평균 차이는 Balanced 기준 −1.28%에서 +0.23%였다. 이 워크로드에서 App P95와 GCC 처리량 사이에 처리량 손실은 관측되지 않았다. Chrome은 입력 사이에 대기하는 시간이 있으므로, 이 실험의 약 93% / 7% Share에는 각 scope가 CPU를 요청한 시간이 반영된다. 지속 경합의 이론 배분은 Figure 1의 C 워커 실험에 적용한다.

### Chrome 양성 대조

| Balanced 조건 | 시행 | Chrome 성공 / 예정 | 평균 (ms) | P95 (ms) | 최종 플래그 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 본 측정, 0 ms 주입 | 3 | 111 / 111 | 9.070 ± 1.364 | 17.467 ± 1.553 | 해당 없음 |
| 양성 대조, 150 ms 주입 | 1 | 37 / 37 | 154.792 | 159.400 | 1 |

양성 대조 P95는 120 ms 문턱을 넘었고, 37개 입력 성공과 최종 시행 검증을 통과했다. 1회 양성 대조에는 시행 간 SD를 산출하지 않았다. 이 결과는 설정한 지연을 DOM–프레임 측정 경로가 감지한다는 도구 검증 근거다. 양성 대조는 본 측정 12회와 별도로 집계했다.

### 해석, 한계 및 Phase B 조건

- Phase A는 단일 WSL2 환경의 Linux cgroup v2 자원 배분을 검증했다. 실제 ARG를 통한 개선과 Controller CPU·RSS 오버헤드는 Phase B에서 측정할 항목이며 현재 모두 미측정이다.
- Chrome 지연은 DOM `click` 시각부터 다음 `requestAnimationFrame` 콜백까지다. 물리 입력에서 DOM 이벤트 생성까지와 콜백 이후 실제 화면 표시는 측정 구간 밖이다.
- 반복 GCC는 Agent의 로컬 CPU 작업을 모사한다. Codex의 외부 LLM 응답, 네트워크 및 전체 작업 생산성은 이 결과로 평가할 수 없다.
- 단일 논리 CPU, 한 종류의 App·Agent 작업, 정책당 3회라는 제한이 있다. 오차 막대는 시행 표준편차다. 통계적 유의성 검정은 수행하지 않았으므로 응답 시간과 작업 완료 시간의 차이는 기술 통계로 읽는다.
- 실제 Run·Weight·Monitor가 연동된 #22 MVP, #17의 실제 PID·scope 추적, #21의 실행 생명주기, #23의 Ubuntu·WSLg 인수 검증을 확보한 뒤 실제 ARG 일반 실행과 정책 조건을 비교한다. 제품 Chrome의 scope 이탈이 확인되는 경우에는 #20의 재편입을 검증한다. 조회 시 #17·#20·#21·#22·#23은 OPEN이며 PR #48·#49는 모두 `CHANGES_REQUESTED`였다. [#17](https://github.com/sys-arg/arg-ubuntu/issues/17) · [#20](https://github.com/sys-arg/arg-ubuntu/issues/20) · [#21](https://github.com/sys-arg/arg-ubuntu/issues/21) · [#22](https://github.com/sys-arg/arg-ubuntu/issues/22) · [#23](https://github.com/sys-arg/arg-ubuntu/issues/23) · [PR #48](https://github.com/sys-arg/arg-ubuntu/pull/48) · [PR #49](https://github.com/sys-arg/arg-ubuntu/pull/49)

### 그림과 재현 명령

그래프 결과는 `/home/peter/arg-benchmark-results/phase-a-report.2026-12-05`에 저장했다. 영어 레이블의 SVG와 8×5인치, 2400×1500 픽셀, 300 DPI PNG를 그림마다 생성했다. `figure-data.csv`에 개별 시행, 지표별 평균·표본 SD·Balanced 대비 변화율 및 측정 콘텐츠 해시가 있다. `verification.json`에는 각 출처의 환경·설정·시행 수·표본 수·재집계 검증이 있다.

| Figure | 파일명 기준 |
| --- | --- |
| 1. CPU Share under Contention | `figure-01-cpu-share-contention` |
| 2. Idle CPU Utilization | `figure-02-idle-cpu-utilization` |
| 3. Application Mean Response Latency | `figure-03-app-mean-latency` |
| 4. Application P95 Response Latency | `figure-04-app-p95-latency` |
| 5. Agent Workload Throughput | `figure-05-agent-throughput` |
| 6. Agent Workload Completion Time | `figure-06-agent-completion-time` |
| 7. CPU Share with Chrome and GCC | `figure-07-cpu-share-chrome-gcc` |
| 8. Positive Control Validation | `figure-08-positive-control` |

저장소 루트에서 Python 3 표준 라이브러리와 시스템에 설치되어 있던 librsvg, Cairo, GObject, DejaVu Sans를 사용한다. 이 그래프 도구는 실측 환경에 새로운 패키지를 추가하지 않는다. 각 실행에서는 기존 결과와 분리된 새 경로를 사용한다. 아래 목록 비교는 동일 환경에서 결과 파일들이 바이트 단위로 같은지 검증한다. 측정 작업을 시작하지 않는다. [그래프 생성 코드](https://github.com/sys-arg/arg-ubuntu/blob/8c91a04f4f44387dcfa8190bc87115c9f91c6f40/tests/benchmark/plot_phase_a.py)

```bash
cd /home/peter/arg-ubuntu-benchmark
data=/home/peter/arg-benchmark-results
out=$(mktemp -d /tmp/arg24-figures.XXXXXXXX)
python3 -B tests/benchmark/plot_phase_a.py \
  --cpu-run "$data/phase-a.QrnFp2jD" \
  --responsive-run "$data/phase-a-responsive.FTsVpwxC" \
  --output "$out/figures"
diff -qr "$data/phase-a-report.2026-12-05" "$out/figures"
```

## Phase B 착수 검증 및 측정 계획

2026년 12월 7일 KST에 Ubuntu 24.04.4 LTS WSL2/WSLg 일반 사용자 환경에서 `1667fcc060f4b2cc597f73b61de9fe5fa3bce910`을 점검했다. 이 SHA는 작업 HEAD, 로컬·원격 `dev` 및 PR #54 병합 커밋과 일치한다. PR #54의 최종 통합 HEAD에는 별도 독립 재리뷰가 없었다. #24의 필수 선행 #10·#14는 모두 Closed·Completed이고, #20은 Closed다. #17·#21·#22·#23은 열려 있으며, #22 전체 완료 전에 가능한 측정 준비와 실제 제품 사전 검증을 진행했다. [#24](https://github.com/sys-arg/arg-ubuntu/issues/24) · [#46](https://github.com/sys-arg/arg-ubuntu/issues/46) · [PR #54](https://github.com/sys-arg/arg-ubuntu/pull/54)

### 실제 제품 사전 검증

`git archive HEAD`로 격리한 트리에서 의존성을 점검하고 `make clean && make`, `./arg --help`, `make -f tests/Makefile test`를 수행했다. 경고 없는 빌드, C 17/17, Python PTY 28/28와 기존 벤치마크 82/82가 통과했다. 격리 트리의 제품 바이너리 SHA-256은 `4208a3776cd3948f131ad825e5ac454bf5d58f0d01dc11bcb35b603ac3ab6f4c`이다. 샌드박스에서 중단된 State I/O를 포함한 전체 제품 회귀는 일반 사용자 권한에서 완료했다.

| 확인 경로 | 관측 결과 |
| --- | --- |
| Run | 분리한 HOME·XDG·Codex 홈에서 제품 TUI로 Codex CLI와 Chrome을 실행했다. WSLg에서 xterm과 Chrome 창을 확인했다. TUI 메인 PID 53828·53941과 각 start time, `systemctl --user show`의 scope, `/proc/PID/cgroup`, `cgroup.procs`가 일치했다. 두 프로그램의 메인 affinity는 CPU 0–19였다. 이 시행은 기능 확인이다. |
| CPUWeight | 두 프로그램이 Running일 때 TUI의 Applied와 형제 `arg-agent.slice`·`arg-app.slice`의 값이 Balanced 100/100, Weight to App 100/400, Weight to Agent 400/100으로 일치했다. 두 slice의 `cpu.max`는 `max 100000`이었다. |
| Monitor | All Groups에 두 그룹 모두 Running/Monitored 1/1로 나타났다. 두 scope의 `usage_usec` 차이는 약 2.19초 동안 Codex 0 µs, Chrome 95,696 µs였다. 약 4.36%의 Chrome 활용률과 0/100 Share는 가까운 시점의 TUI 4.2%와 0/100에 부합했다. `memory.current`도 각각 약 989.5, 1,017.2–1,017.5 MiB였다. 표본 구간이 달라 마지막 자릿수는 다를 수 있다. |
| 선택 Stop | 기본 Cancel을 확인하고 Chrome만 종료했다. 원래 Chrome PID/start time과 scope가 사라졌고 Codex의 동일 PID/start time·소속은 유지됐다. |
| Stop All and Exit | Chrome을 다시 실행한 뒤 한 번의 제품 요청으로 Codex·Chrome을 종료했다. Controller의 종료 코드는 0이었고 두 원래 PID/start time과 workload scope 및 시험 Chrome 프로필이 제거됐다. 세 ARG 상위 slice는 active, `populated 0`으로 남았다. |
| 환경 진단 | 사용자 D-Bus와 CPU controller, X11/XWayland를 확인했다. #23 환경 스크립트는 앞선 빈 TUI 세션이 남긴 ARG slice를 발견해 1을 반환했다. 소유권과 `populated 0`, 하위 workload scope 부재 및 Controller 잠금 해제를 확인한 뒤 검증했다. |

두 유예 결함은 동일 통합 SHA의 Lifecycle 코드를 사용한 격리 fixture에서 모두 재현했다. 첫째, 살아 있는 원래 메인과 inactive/MISSING Unit을 10–13초에 관측하면 요청은 `ETIMEDOUT`이고 `stop_pending=false`지만 인스턴스와 Monitor 입력은 `Stopping`으로 남았다. 둘째, 선택 Stop의 일시적 프로필 정리 `EBUSY` 이후 새 Stop All에서 실제 정리 2/2인데도 완료 1·실패 1이었다. 자연 종료 대조는 완료 2·실패 0이었다. 실제 WSLg에서 확인한 일반 Stop 성공과 오류 주입 결과를 구분한다. 측정 시행 중 종료 실패·잔류·확인 불가가 생기면 결과 및 원인을 보존하고 다음 시행을 중단한다. [PR #53 독립 재리뷰](https://github.com/sys-arg/arg-ubuntu/pull/53#pullrequestreview-6211337433)

WSLg 증거는 `/tmp/arg24-b-live-bzz83pdl`의 TUI 화면, 두 번의 `collect_evidence.sh` 결과, PID/start time 기록과 종료 로그에 있다. 격리 빌드·재현 코드는 `/tmp/arg24-phase-b-product.saeKLX0F`에 있다. 이 경로의 기능 확인과 CPU 보정은 공식 Phase B 표본에 포함하지 않는다.

### 기존 수집기 호환성

- `benchmark.py prepare share --cpu 2 --warmup 5 --seconds 30`은 실제로 실행기를 두 개 만들었다. 현재 제품 Run은 임의 실행기 경로를 받지 않고 검증된 프로그램 Catalog를 실행한다. Codex는 제품 xterm에서 시작하며 Chrome은 공식 설치 파일, 제품이 만든 프로필과 고정 시작 URL을 사용한다. 기존 실행기에 대한 새 Run UI나 실행 파일 바꿔치기는 전제하지 않는다.
- 기존 Chrome 프로브는 벤치마크 런처가 소유한 브라우저, 로컬 페이지 및 `DevToolsActivePort`를 요구한다. 현재 제품 Chrome은 그 CDP 플래그를 사용하지 않는다. 실제 Run을 유지하는 방안으로 격리 브라우저의 검증된 WSLg X11 창에서 로컬 페이지를 열고, XTEST 입력과 페이지의 루프백 응답을 대조하는 시험을 우선 검토한다. 창 소유권·가시성·표본 마감을 CDP 경로와 같은 수준으로 확인하고 150 ms 양성 대조 및 99% 성공 기준을 검증한다. 일반 실행에도 동일한 입력 방식을 적용한다.
- Agent의 합성 부하는 실제 Run으로 생성된 구분 가능한 Agent 자식 경로에서, App의 부하는 제품이 실행한 Chrome의 렌더러 또는 합의된 App 작업 경로에서 발생해야 한다. 격리 Agent에서 재현 가능한 로컬 작업 전달 경로를 A·C 담당자와 먼저 확인한다. 그런 경로가 확보되지 않으면 관리 조건을 미측정으로 둔다. C/C 원형을 실제 App Run 경로로 연결할 수 없으면 브라우저 Web Worker 대비는 별도 Chrome 작업으로 기록한다.
- 기존 `observe`의 실제 PID, Unit·InvocationID, 공통 부모, 커널 가중치, Controller 바이너리·CPU/RSS 확인은 재사용한다. 현재 한 CPU만 허용하는 설정, 대표 스레드 affinity, 단일 GCC 루프 및 고정된 런처 부모 관계는 다중 CPU와 제품 재편입에 맞게 검증을 보강해야 한다. 제품 scope에 직접 프로세스를 편입하거나 커널 가중치를 직접 설정하면 Run·Weight 실측의 대체가 될 수 없다.
- 기존 `ordinary`는 ARG 이름의 active slice가 보이면 중단한다. 최신 제품은 종료 후에도 빈 slice를 남기므로, 일반 실행은 Controller 잠금 해제와 관리·벤치마크 scope 부재를 확인한 뒤, 정체가 확인된 빈 ARG slice만 별도 기록하도록 Phase B 전용 사전 점검을 수정한다. 일반 실행과 ARG의 cgroup 계층 차이는 남긴다. 일반 실행에 두 그룹 전용 cgroup이 없다면 C 워커 CPU 시간·Chrome 지연·GCC 작업량만 동일 지표로 비교한다.

### 워크로드와 조건 선택

WSL2가 제시한 CPU 토폴로지에서 같은 코어의 SMT 형제를 피한 후보는 `2`, `2,4`, `2,4,6,8`이다. 실행할 때 cpuset과 프로세스 affinity를 다시 대조한다. 수집기·루프백 입력 서버·ARG TUI는 후보 및 후보의 SMT 형제 밖에서 실행한다. 같은 Linux 계정의 #23 인수 테스트와 고부하 작업을 모두 마친 뒤 시행한다.

| 목적 | CPU 수 N에 맞춘 부하 |
| --- | --- |
| 지속 경합 Share | 같은 N개 CPU에 Agent와 App 각 N개의 결정적 워커를 배치한다. C 워커를 사용할 수 있을 때는 각 논리 CPU에 그룹당 하나를 고정하고 배치 진행과 개별 CPU 시간을 보존한다. |
| Chrome 응답성과 GCC 작업량 | Agent는 N개의 독립적인 고정 GCC 작업 큐와 고유 출력 파일을 사용한다. App은 로컬 페이지의 주 스레드 입력 작업과 N개의 고정 작업량 Web Worker를 사용한다. 각 Web Worker는 일정한 계산 배치를 완료하고 진행을 기록한다. 탭·코드·입력 간격·동시 작업 수는 한 N의 네 정책에서 고정한다. |
| App 유휴와 오버헤드 | 동일 Agent 부하에서 App 잔여 작업을 검증하고, 유휴 조건에서는 App 워커를 시작하지 않는다. 별도로 같은 ARG 바이너리·Monitor 모드에서 관리 중과 관리 대상 0개의 Controller를 샘플링한다. |

Phase B 설계에 앞서 C 워커 두 그룹만 직접 실행한 단기 호스트 보정에서 3초 구간 CPU 용량 대비 합산 활용률은 1개 97.28%, 2개 97.10%, 4개 97.20%였다. 모든 워커는 다섯 구간에서 진척이 있었다. 이 수치는 affinity·병렬도 배치의 동작 확인이며, 정책·Chrome·GCC 효과는 보여주지 않는다.

본 실험 환경을 고르는 기준은 정책 결과를 열기 전에 고정한다. 각 N에서 5초 워밍업과 10초 관측으로 각 역할을 단독 실행한 뒤 Balanced 동시 부하를 2회 반복한다. 단독 실행은 역할 각각이 `N × 관측 경과 시간` 기준 85% 이상을 사용하는 구간이 5개 중 4개 이상이어야 한다. 동시 부하는 두 역할이 5구간 모두 전진하고, 합산 사용량이 같은 용량 분모의 85% 이상인 구간이 5개 중 4개 이상이어야 한다. 그룹 `cpu.pressure`의 `some total` 증가와 작업 대기·진행 기록으로 실제 경합을 교차 확인한다. affinity·소속·Unit/InvocationID, 가중치와 quota, 브라우저 가시성, GCC 오류 및 표본 유효성을 함께 확인한다. 양쪽이 충분히 CPU를 요청하는지 판단할 때 P95·정책 간 개선율을 기준으로 쓰지 않는다.

2 CPU를 주 실험으로 우선 선정하고, 기술 기준 미달이면 사전에 정한 순서로 4 CPU, 1 CPU를 고려한다. 통과한 나머지 크기는 별도 민감도 결과로 표시한다. 모든 후보·제외 사유와 원시값을 보존한다. 공식 시행은 일반 실행·Balanced·Weight to App·Weight to Agent 네 조건을 사전 고정 순서로 순환하며, 정책당 3회 이상을 확보한다. 5초 워밍업, 30초 창, Chrome 0.8초 간격을 기본으로 한다. 서로 다른 CPU 수, 벤치마크 코드, 제품 SHA, 입력 경로와 워크로드는 같은 통계로 합치지 않는다.

### 변경 범위와 측정 착수 조건

- `tests/benchmark/benchmark.py`와 `evidence.py`에 Phase B의 CPU 목록·실제 제품 런처 검증·빈 slice 처리를 추가한다. CPU 집계는 용량 대비 활용률 `100 × ΔCPU시간 ÷ (N × 경과 시간)`과 두 그룹 시간 합을 분모로 한 Share를 모두 기록하고, 기존 코어 환산 사용률도 별도 열로 보존한다.
- `workload.py`·`app.html`과 제품 Chrome 수집 경로에 병렬 큐와 App 부하, 마감·sample ID·격리 브라우저 확인을 추가한다. `results.py`에는 CPU 목록·부하 설정으로 집계 그룹을 분리하고, GCC 완료 건수·jobs/s·작업 시간, Chrome 평균·P95·실패·누락, 유휴 활용, Controller CPU·RSS를 내보낸다. Phase A 단일 CPU 명령과 원시 스키마 및 기존 CSV 재집계는 회귀 검증한다.
- 기존 82개 회귀에 다중 워커, 소속·affinity 장애, 제품 실행기 연결 실패, 마감과 종료 관측의 경계, 일반 실행의 빈 slice와 실제 잔류 구분, Chrome의 37슬롯 양성 대조를 보강한다. 실험 연결과 변경 후 독립 검증을 마친 뒤 별도 원시 경로에서 공식 측정을 시작한다.
- 제품 Run이 합성 작업 실행 계약을 확인하고 Chrome 입력·부하 교정과 정리 검증을 통과하기 전에는 기존 `observe`·`ordinary` 명령의 결과를 공식 Phase B로 사용하지 않는다. 공식 Phase B 및 Controller 오버헤드 실측은 미실시다.

보존 및 현재 인터페이스를 재확인하는 명령은 아래와 같다. 마지막 `prepare`는 레거시 실행기 생성만 확인한다.

```bash
cd /home/peter/arg-ubuntu-benchmark
stage=$(mktemp -d /tmp/arg24-product.XXXXXXXX)
git archive 1667fcc060f4b2cc597f73b61de9fe5fa3bce910 | tar -x -C "$stage"
(
  cd "$stage"
  pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c &&
    make clean && make && make -f tests/Makefile test && ./arg --help
)
python3 -B -m unittest discover -s tests/benchmark -v
python3 -B tests/benchmark/benchmark.py preflight
python3 -B tests/benchmark/benchmark.py prepare share --cpu 2 --warmup 5 --seconds 30 \
  --output "$stage/legacy-prepare"
lscpu -e=CPU,CORE,SOCKET,ONLINE
```

## Phase B 실제 제품 수집기

제품 기준은 PR #54의 `1667fcc060f4b2cc597f73b61de9fe5fa3bce910`이다. 벤치마크는 실제 ARG가 적용한 정책과 소유한 Unit을 읽는다. 제품 소스, cgroup 제어 및 Phase A의 원시 파일·CSV·그래프 생성 경로는 그대로 유지된다. [#24](https://github.com/sys-arg/arg-ubuntu/issues/24) · [수집기](https://github.com/sys-arg/arg-ubuntu/blob/8c91a04f4f44387dcfa8190bc87115c9f91c6f40/tests/benchmark/phase_b.py)

### 실행과 지표의 정의

- **Agent**는 실제 Run의 Codex다. 전용 `CODEX_HOME`의 UNIX 소켓에서 peer의 UID·PID·시작 시각·실행 파일·cgroup을 대조한 뒤 App Server의 `command/exec`로 고정 argv를 실행한다. Codex 샌드박스의 PID를 호스트 PID·시작 시각과 대조하며, 프로젝트 작업 경로 쓰기와 네트워크 제한을 유지한다. LLM 요청 경로는 쓰지 않는다. 실제 호스트에서 CLI 0.172.0의 Run과 동일 scope의 App Server 프로세스를 대조했다. [Codex App Server](https://github.com/openai/codex/tree/main/codex-rs/app-server)
- **App**은 제품 Run에서 시작한 격리 Chrome이다. 부하는 루프백 페이지의 Web Worker N개에서 발생한다. 제품 Chrome에는 CDP 디버그 포트가 없으므로 X11/XWayland에서 검증한 창에 XTEST 포인터 입력을 보낸다. 창 소유 PID, 인스턴스 시작 시각·프로필·cgroup, 문서 가시성과 초점, 입력 지점 및 슬롯 마감을 확인한다. 주 지표는 신뢰된 DOM `click`의 핸들러가 시작된 시점부터 다음 RAF까지다. P95는 시행에서 성공한 표본을 정렬해 `ceil(0.95 × n)`번째 값을 사용한다. 입력 미전달·실패·누락은 별도 기록한다. 불확실한 입력이 전달되면 이후 슬롯도 격리하며 `comparable` 판정은 99% 성공 기준과 입력 유효성에 따른다.
- **Share**는 제품 조건에 따라 Codex가 실행한 C 워커 N개와 Chrome Web Worker N개를 같은 CPU 집합에서 지속적으로 경합시킨다. C/C의 결정적 대칭 커널 대조는 Phase A 자료를 사용한다. 현재 제품 App Run에는 임의 네이티브 C 워커를 실행할 승인된 인터페이스가 없어, 제품의 C/Web Worker 조합을 C/C로 표시하지 않는다.
- **반응성과 작업량**은 Chrome Web Worker N개와 Agent의 GCC 큐 N개를 함께 사용한다. 각 큐에는 고유 출력이 있으며 경계에 걸친 작업을 별도로 센다. GCC 드라이버 및 `cc1`·`as`의 예상 cgroup과 CPU를 검증한다. Chrome renderer와 하위 프로세스의 소속 및 실제 스레드 affinity를 관측한다. 두 실험의 합성 부하를 Codex의 전체 생산성으로 해석할 수 없다.
- **유휴와 오버헤드**는 App에 합성 부하가 없는 창에서 Agent를 관측한다. 관리 조건의 유휴 App은 각 구간에서 CPU 용량의 1% 미만인지 확인한다. Controller는 실제 PID와 바이너리를 식별한 뒤 첫·마지막 tick 차이와 실제 단조 시계 경과로 CPU를 계산하고 RSS 평균·최댓값을 함께 기록한다. `controller-idle`, `agent-only`, `responsive`, `switch`와 Monitor 활성 상태를 구분한다.
- **정책 전환**은 같은 인스턴스로 Balanced → App 우선 → Agent 우선 → Balanced 순서로 진행한다. 각 새 정책은 제품 TUI의 Applied와 커널 값이 일치한 뒤 지정된 시간에 `confirm`으로 기록한다. 측정 구간에 PID·시작 시각·scope·가중치가 바뀌면 실패로 남긴다.
- **CPU 분모**는 한 논리 CPU 사용률 `100 × ΔCPU / 경과 시간`, 선택한 CPU 용량 대비 비율 `100 × ΔCPU / (N × 경과 시간)`, 두 그룹 사이 Share `100 × 그룹 ΔCPU / (Agent ΔCPU + App ΔCPU)`로 구분한다. No ARG는 관리 scope를 생성하지 않는 실제 일반 실행이다. 전용 그룹 카운터가 없으므로 No ARG의 그룹 Share는 비워 둔다. 사용자 버스·Controller 잠금과 정확한 빈 ARG slice를 확인하며 조회 불가나 잔류가 있으면 진행하지 않는다.
- **정리**는 실제 TUI Stop 결과와 PID·시작 시각, 두 scope의 Unit·ControlGroup, 격리 프로필의 실제 부재를 별도로 기록한다. `finalize`에서 정리를 확인하기 전에는 같은 결과 디렉터리의 다음 시행을 시작할 수 없다. 실패와 재시도는 별도 항목으로 보존한다.

### 독립 검증과 최소 시험 명령

저장소 루트에서 `python3 -B -m unittest discover -s tests/benchmark -v`로 기존 및 신규 회귀를 실행한다. 실제 경로 검증 시에는 같은 계정의 ARG 인수 테스트·성능 실험을 마치고, 작업 파일과 실행 중 프로세스가 섞이지 않는 검증 전용 환경을 사용한다. 아래는 Agent 단독 스모크다. 둘째 터미널의 PID는 제품 Stop 화면과 실제 PID·scope 증거에서 가져온다.

```bash
cd /home/peter/arg-ubuntu-benchmark
bench=tests/benchmark/phase_b.py
series=$(mktemp -d /tmp/arg24b.XXXXXXXX)
arg_bin=/path/to/clean/arg
trial="$series/agent-smoke"
python3 -B "$bench" prepare --root "$trial" --cpus 2,4 --experiment agent-only \
  --condition balanced --purpose smoke --warmup 2 --seconds 4
# 첫 번째 터미널에서 Controller를 실행하고 Run에서 Codex를 시작한다.
python3 -B "$bench" launch --root "$trial" --role controller --arg-bin "$arg_bin"
# 둘째 터미널에서 controller_pid와 agent_pid를 확인해 관측한다.
python3 -B "$bench" run --root "$trial" --exclusive --controller-pid "$controller_pid" \
  --agent-pid "$agent_pid" --arg-bin "$arg_bin" --monitor-state active \
  --note 'TUI Codex Running, Balanced Applied, Monitor 관측'
# 실제 TUI의 Stop All and Exit로 종료한 뒤 별도로 확인한다.
python3 -B "$bench" finalize --root "$trial" --note 'TUI Stop All and Exit 결과와 종료 코드 기록'
```

Chrome 스모크는 `--experiment app-only`로 준비하고 제품 Run에서 Chrome을 시작한다. `xwininfo -root -tree`와 `xprop -id "$chrome_window" _NET_WM_PID`로 확인한 창만 `run --app-pid "$app_pid" --window "$chrome_window"`에 전달한다. 수집기가 출력한 루프백 URL을 그 Chrome 창에서 열고 해당 페이지를 전경으로 유지한다. 활성 WSLg 좌석을 확인하지 못하면 75초 안에 `trial.json`에 실패를 기록한다. 실제 반응성 스모크는 `responsive`로 두 역할을 시작하고 같은 창 검증을 적용한다.

### 독립 검증 후 사전·본 실험 명령

공식 실행 전에 검증 결과의 참조를 `review`에 기록한다. 사전 실험은 CPU 후보 `2,4`, `2,4,6,8`, `2`마다 `agent-only` 1회, `app-only` 1회, `responsive` 2회를 Balanced에서 실시한다. 5초 워밍업과 10초 측정을 사용한다. 역할 단독 조건에서 각 역할별 85%, 동시 조건에서 합계 85%, 양쪽 진척 및 CPU pressure를 각각 확인한다. 실패를 포함한 12개 경로가 있어야 `select`가 후보를 판정한다. 지연이나 정책 효과의 크기는 선택 입력이 아니다.

```bash
bench=tests/benchmark/phase_b.py
cpu_mask=2,4
experiment=responsive
repeat=1
trial="$series/pilot-$cpu_mask-$experiment-$repeat"
python3 -B "$bench" prepare --root "$trial" --cpus "$cpu_mask" --experiment "$experiment" \
  --condition balanced --purpose pilot --warmup 5 --seconds 10 --repeat "$repeat"
# launch로 Controller를 시작하고 TUI에서 지정한 역할을 실행한다.
# 해당 실험에 필요한 PID·창 인자만 run에 지정한다.
python3 -B "$bench" run --root "$trial" --exclusive --controller-pid "$controller_pid" \
  --arg-bin "$arg_bin" --agent-pid "$agent_pid" --app-pid "$app_pid" --window "$chrome_window" \
  --monitor-state active --note "$tui_evidence" --independent-review "$review"
python3 -B "$bench" finalize --root "$trial" --note "$stop_evidence"
# 정리 상태 및 실패를 포함한 전체 사전 실행을 함께 전달한다.
python3 -B "$bench" select "$series"/pilot-* --output "$series/selection.json"
```

선택된 CPU 집합에서 별도의 Balanced `responsive` 양성 대조를 `--purpose pilot --seconds 30 --delay 150`으로 준비해 같은 수집·정리를 거친다. 37개 모두 성공, P95 120 ms 이상과 유효한 경쟁·정리가 필요하다. 양성 대조는 일반 측정에 합산하지 않는다.

```bash
cpu_mask=$(python3 -c 'import json,sys; print(",".join(map(str,json.load(open(sys.argv[1]))["selected"])))' "$series/selection.json")
policy=balanced
experiment=responsive
repeat=1
trial="$series/main-$experiment-$policy-$repeat"
python3 -B "$bench" prepare --root "$trial" --cpus "$cpu_mask" --experiment "$experiment" \
  --condition "$policy" --purpose main --repeat "$repeat"
# 실제 Run과 Weight로 원하는 정책을 선택하고, Monitor를 연 뒤 수집한다.
python3 -B "$bench" run --root "$trial" --exclusive --controller-pid "$controller_pid" \
  --arg-bin "$arg_bin" --agent-pid "$agent_pid" --app-pid "$app_pid" --window "$chrome_window" \
  --monitor-state active --note "$tui_evidence" --independent-review "$review" \
  --selection "$series/selection.json" --positive-control "$positive"
python3 -B "$bench" finalize --root "$trial" --note "$stop_evidence"
python3 -B "$bench" summarize "$series"/main-* --output "$series/csv-phase-b"
```

No ARG는 같은 `prepare`에서 `--condition no-arg`를 쓰고 별도 터미널에서 `launch --role agent`, `launch --role app`을 실행한다. `run`에서 Controller와 제품 바이너리 인자를 빼고 동일한 작업·창·측정 조건을 사용한다. `idle`의 시험 Chrome은 `about:blank`에 둔다. Chrome 입력이 없는 Share·idle·오버헤드 실행에는 `--positive-control`이 필요 없다. `switch`에서는 수집기가 전환을 알릴 때 TUI에서 새 정책을 확인하고 `python3 -B "$bench" confirm --root "$trial" --index "$index" --note "$tui_evidence"`로 기록한다. 본 비교는 동일한 실험 조건에서 네 정책을 고정 순서로 순환하고 정책당 3회 이상 반복한다.

### 제품 호스트 스모크 결과

- Agent 단독 2 CPU 스모크에서 실제 ARG가 실행한 Codex의 App Server가 `command/exec`를 종료 코드 0으로 반환했다. 샌드박스 PID 2를 호스트 PID 4407과 대조했고, GCC 큐 CPU 2·4에서 각각 9개 성공 기록 및 `cc1`·`as`의 배치를 확인했다. 4초 측정창 안에 시작과 끝이 포함된 성공 컴파일은 10개였다. Controller CPU·RSS 표본도 수집했다. 이 작업 수치는 전달 경로 확인용이다.
- App 단독 스모크에서 실제 Chrome 메인 PID, 창, 관리 scope, 격리 프로필, renderer를 포함한 자식과 재부모화된 Crashpad를 확인했다. 시험 페이지가 `visible=true`를 보고했으나 DOM 초점과 검증한 X11 창의 focus가 모두 false였다. 마감까지 입력을 발행하지 않았고 반응성 표본은 없다. 활성 WSLg 좌석에서 trusted XTEST 입력 및 150 ms 양성 대조를 확인한 뒤 Phase B 독립 검증을 완료해야 한다.
- 두 격리 스모크는 제품 Stop All에서 Controller 종료 코드 0이었다. 원래 PID·scope·시험 Chrome 프로필의 부재를 검증했다. 공식 사전 실험과 본 측정은 미실시다.

### Chrome 양성 대조와 수동 창 준비

양성 대조는 실제 ARG가 실행한 Codex와 Chrome으로만 진행한다. CPU 마스크 `2,4`에는 Agent GCC 큐와 Chrome Web Worker를 각각 두 개 둔다. 준비 5초와 측정 30초를 분리한다. `150 ms` 지연은 신뢰된 클릭을 수신한 뒤 페이지 안에 주입한다. P95가 120 ms 이상이고 37슬롯 전부에서 입력 증거가 유효하며 실제 경쟁과 종료가 확인되어야 한다. 긍정 결과가 나오더라도 별도 양성 대조 기록으로 보존한다.

```bash
cd /home/peter/arg-ubuntu-benchmark
bench=tests/benchmark/phase_b.py
series=$(mktemp -d /tmp/arg24-positive.XXXXXXXX)
positive="$series/positive"
arg_bin=/path/to/clean/arg
python3 -B "$bench" prepare --root "$positive" --cpus 2,4 --experiment responsive \
  --condition balanced --purpose smoke --warmup 5 --seconds 30 --delay 150
# 첫 번째 터미널에서 실행하고 실제 Run으로 Codex와 Google Chrome을 시작한다.
python3 -B "$bench" launch --root "$positive" --role controller --arg-bin "$arg_bin"
# 둘째 터미널에서 제품 PID 및 Chrome 창 XID를 확인한다.
xwininfo -root -tree
xprop -root _NET_ACTIVE_WINDOW
xprop -id "$chrome_window" _NET_WM_PID
python3 -B "$bench" run --root "$positive" --exclusive --controller-pid "$controller_pid" \
  --arg-bin "$arg_bin" --agent-pid "$agent_pid" --app-pid "$app_pid" --window "$chrome_window" \
  --activate-test-window --focus-timeout 180 --monitor-state inactive \
  --note '제품 TUI의 Codex·Chrome Running 및 Balanced Applied를 확인'
# 제품의 Stop All and Exit를 마친 후 실제 정리를 확인한다.
python3 -B "$bench" finalize --root "$positive" --note "$stop_evidence"
```

1. 수집기가 출력한 루프백 URL을 **검증한 시험용 Chrome 창**에서 연다. 별도 시험 프로필의 기존 인스턴스로 URL이 전달됐는지는 Chrome PID와 시작 시각을 다시 확인한다.
2. Windows 데스크톱에서 시험 Chrome의 **ARG Phase B local input** 탭을 선택한다. 준비 중 흰색 시험 페이지 중앙의 **ARG Phase B local input** 버튼을 한 번 클릭하고 포인터를 그 위에 둔 채 버튼에서 손을 뗀다. `chrome-readiness.json`이 `ready: true`이면 실험 준비가 진행된다. 활성화 이후 약 45초 동안 포인터 움직임, 추가 입력, 창 전환을 피한다. 이 명령은 최대 180초 동안 창과 페이지 조건이 충족되기를 기다린다.
3. `chrome-window.json`에는 URL과 창의 PID·XID가 남는다. `chrome-readiness.json`에는 X11 활성 창·입력 포커스, XTEST 지원 및 실제 포인터의 X11 창 계층, 문서 가시성·`document.hasFocus()`와 시험 버튼의 hover가 남는다. XWayland에서 활성 창 속성이 비어 있어도 실제 X11 포커스와 포인터가 모두 검증한 창에 속해야 한다. 각 슬롯에서 DOM 버튼의 포인터 위치, X11 소유 PID·포커스·포인터 대상과 누른 버튼이 없는 상태를 재검사한다. 시험 도중 포커스·가시성이 사라지거나 입력 전송 이후 응답을 확인할 수 없으면 이후 클릭을 중단한다.
4. `responses.jsonl`의 성공은 X11 입력, 신뢰된 DOM `click`, 왼쪽 버튼, 정확한 대상 요소, 해당 슬롯의 준비 및 입력 이후 핸들러 실행, 다음 RAF가 확인된 경우만 센다. 브라우저와 수집기는 각각 자신의 단조 시계에서 구한 경과 시간을 사용한다. 한 슬롯은 한 표본만 가진다. `trial.json`의 `chrome_input_summary`에는 예정·발행·성공·누락·실패·신뢰 입력 수, 평균·P95 및 양성 대조 측정 판정을 남긴다. 전체 양성 대조 합격에는 `cleanup.json`의 종료 성공도 필요하다. 준비에 실패한 경우 `window_armed=false`이며 응답 지연은 미측정이다.

Phase A는 CDP 입력에서 DOM 이벤트 타임스탬프부터 다음 RAF까지를 쟀고, Phase B는 확인된 X11 창의 XTEST 클릭을 받은 DOM 핸들러 시작부터 다음 RAF까지를 잰다. Phase B의 브라우저 수신 이전 대기 시간과 물리적 화면 출력은 지표 범위 밖이다. 네이티브 이벤트 타임스탬프는 진단용으로 함께 보존한다. 입력 경로, 측정 시작점, CPU 수와 작업 부하가 다른 두 실험의 지연을 직접 합산하거나 인과적 변화율로 제시하지 않는다. Phase A의 대칭 C/C 실험은 상대 CPUWeight의 커널 배분을 확인한다. Phase B의 C/Web Worker와 GCC/Web Worker는 실제 제품에서 경합하는 이질적 작업이며, 관측 Share는 정책과 각 역할의 CPU 수요·계산 진척·affinity를 함께 고려해 해석한다.

2026-12-07 KST 실제 제품 시험에서 Chrome PID 12184, 시작 tick 666319, X11 창 `0x800003` 및 전용 프로필과 ARG App scope를 대조했다. renderer 4개의 메인 affinity는 모두 `[2,4]`였다. 루프백 문서는 `visible`과 중앙 대상 확인을 보고했지만, 600초 동안 DOM 포커스는 false였고 X11 활성 창·입력 포커스는 모두 0이었다. 제품 창의 활성화 요청 뒤에도 같은 상태였다. 더 깊은 WSLg 포커스 사유는 확인하지 못했다.

시행은 입력창이 생성되기 전에 실패했다. 예정 37, 발행·유효·신뢰된 클릭 0, 미발행 37, 개별 실패 0, 양성 대조 0이며 평균과 P95는 미측정이다. Web Worker 두 개의 설정은 확인했으나 측정 창 전에 워커를 활성화하지 않았으므로 계산 진척과 CPU 사용량은 미검증이다. 첫 Stop All은 1/2 부분 완료였다. 두 원래 PID와 scope는 이미 사라졌고 전용 Chrome 프로필은 남아 있었다. 같은 검증 Controller에서 제품 Stop All을 한 번 재시도해 종료 코드 0, 원래 scope·프로필 부재를 확인했다. 첫 실패 및 재정리 기록은 `~/arg-benchmark-results/phase-b-chrome-positive.Nfe5CJQ0`에 보존했다.

### Phase B 양성 대조 재검증 결과

동일 제품 HEAD에서 사용자 수동 조작으로 XWayland 창 `0x600003`과 DOM의 포커스, 실제 X11 포인터의 창 계층, DOM 시험 버튼의 hover를 함께 확인했다. `_NET_ACTIVE_WINDOW`와 XGetInputFocus가 시험 창으로 전환됐다. 사용자가 올려둔 포인터에서 XTEST의 버튼 누름과 놓기를 실행했다. 초기 재시도의 포인터 위치 확인 실패, 이후 신뢰된 클릭의 벽시계 비교 실패 및 최종 양성 대조를 각각 `positive`, `retry`, `control`에 보존했다.

최종 양성 대조의 Chrome PID는 `48900`, 시작 tick은 `942350`이었다. 실제 product App scope와 그 안의 renderer PID `49330`, Web Worker TID `52021`, `52022`를 확인했다. renderer와 두 스레드의 affinity는 모두 `2,4`였다. 두 워커는 다섯 구간 모두에서 전진했다. 창 첫 시점과 마지막 시점의 누적 배치는 각각 `28178 → 183485`, `28655 → 172605`였다. Chrome App cgroup의 `cpu.stat`은 30초 동안 43.352 CPU초 증가했다. 두 논리 CPU 전체 용량 대비 72.26%이며, 시행 내 Agent와 App의 사용률 합은 96.23%였다. 두 그룹 CPU PSI와 진행 조건, 시작·측정 구간의 Balanced 100/100을 확인했다. Agent의 독립 GCC 큐 두 개에서 CPU 2·4의 `cc1`과 `as`를 확인했다. 창 안에서 완료한 작업은 22개였고 실패 0개였다. 실제 Codex App Server `command/exec` 종료 코드는 0이었다.

| 구분 | 최종 스모크 |
| --- | ---: |
| 예정 / 발행 / 성공 / 신뢰 클릭 | 37 / 37 / 37 / 37 |
| 응답 실패 / 누락 | 0 / 0 |
| 평균 / P95 | 158.31 ms / 239.60 ms |
| 주입 지연 / 합격 기준 | 150 ms / P95 ≥ 120 ms |
| 최종 양성 대조 플래그 / 정리 | 1 / 확인 |

브라우저의 `timeOrigin + event.timeStamp`를 수집기 벽시계와 직접 뺀 값은 최종 실험에서도 약 1.234–2.412초 차이가 났다. 슬롯 준비 및 처리까지의 경과 시간과 native dispatch 및 서버 수신까지의 경과 시간으로 검증한 표본은 모두 통과했다. 이 기록만으로 두 시계가 어긋난 WSLg 내부 원인은 확정할 수 없다. DOM 응답 기록의 `isTrusted`는 브라우저 입력 경로를 입증하며, 사용자는 측정 중 추가 물리 입력을 하지 않아야 한다.

`~/arg-benchmark-results/phase-b-chrome-retry.F7W4x3mG`에 양성 대조 및 이전 두 실패의 원시 JSON·JSONL, GCC 로그, 환경·버전 및 정리 기록을 보존했다. `sha256sum -c SHA256SUMS`로 확인할 수 있다. 최종 시행은 스모크이며 공식 환경 선택에 사용할 자료는 독립 검증 승인 후 동일 설정으로 수집한다. 정책 비교와 Controller 오버헤드의 본 측정은 미실시다.

## UTM 제품 측정 사전 점검

2026-12-07 KST에 Ubuntu 24.04.4 LTS ARM64 UTM VM을 확인했다. 제품 인수 PR #55는 PR #54의 `1667fcc060f4b2cc597f73b61de9fe5fa3bce910`을 측정 기준으로 인계했다. 당시 원격 `dev`의 `51c677cae20516e2d9c9e605776f31a212c66cd7`은 해당 제품 커밋 이후 인수 문서만 변경했다. 작업 사본에 인계한 도구와 문서 20개를 복원하고, 기존 WSLg 스모크 및 검증 로그의 체크섬과 Chrome의 신뢰 입력 37/37, 평균 158.31 ms, P95 239.60 ms 및 정리를 대조했다. [제품 통합 #54](https://github.com/sys-arg/arg-ubuntu/pull/54) · [제품 인수 #55](https://github.com/sys-arg/arg-ubuntu/pull/55)

| 점검 대상 | UTM 확인 결과 |
| --- | --- |
| Linux 세션 | 일반 사용자, systemd 255, cgroup v2 CPU 컨트롤러, 허용 논리 CPU `0–5` |
| 스토리지 | 가상 디스크 32 GiB, LVM 파티션 28.9 GiB, 루트 논리 볼륨 14.5 GiB, 마운트 여유 272 MiB. 볼륨 그룹의 미할당 용량 확인에는 관리자 인증이 필요했다. |
| 빌드와 GUI | GCC, Make, Python 3, `xterm`, `Xvfb`, `xwininfo`, `xprop`, `google-chrome` 사용 가능. `pkg-config`와 현재 콘솔의 `DISPLAY`·`WAYLAND_DISPLAY`는 확인되지 않았다. |
| 사전 실험 이식 | 6-vCPU UTM에서는 기존 4-CPU 후보 `2,4,6,8`을 사용할 수 없다. 이 환경의 후보를 `2,4` → `1,2,4,5` → `2`로 사전 지정하고 `utm-6vcpu` 프로필로 기록한다. 설치된 Codex의 경로를 명시해 제품과 일반 실행에 같은 설치를 사용한다. |

UTM에서 앞서 수행한 단일 vCPU의 임시 systemd 서비스 확인과 WSLg 양성 대조는 사전 증거로 유지한다. UTM 공식 사전 실험, 제품 정책 비교 및 Controller 오버헤드의 본 측정은 미실시다. macOS에서 실행 가능한 지표 계산·입력 검증·시행 선택 테스트 17개가 통과했다. 전체 108개는 Linux 전용 affinity API와 경로·도구 차이로 macOS에서 통과하지 못했다. 인계된 Ubuntu 실행 로그에는 108개 통과가 기록돼 있다.

UTM에서는 모든 `prepare`에 `--host-profile utm-6vcpu --codex-bin "$(command -v codex)"`를 추가하고, `select`에도 `--host-profile utm-6vcpu`를 전달한다. 수집기는 CPU 접근 범위와 SMT 형제, 수집기용으로 남는 CPU를 실행 전 재검증한다. 서로 다른 프로필의 사전 시행은 한 번의 선택에 포함하지 않는다. UTM에서 공식 Chrome 양성 대조를 다시 실행한다.

### UTM 제품 빌드와 초기 작동 확인

- 기존 32 GiB 가상 디스크에서 `ubuntu-vg`의 미할당 14.47 GiB를 확인했다. 루트 논리 볼륨과 ext4를 10 GiB 확장해 `df -h /`에서 9.8 GiB 여유를 확인했다. Ubuntu 패키지로 개발 라이브러리, `pkgconf`, Xorg, xinit 및 Openbox를 설치했다. 빌드 라이브러리 6개를 `pkg-config --modversion`으로 조회했다.
- 읽기 전용 ISO로 제품 Git 번들과 벤치마크 소스를 옮기고 Ubuntu에서 두 파일의 SHA-256을 대조했다. 제품 커밋 `1667fcc060f4b2cc597f73b61de9fe5fa3bce910`에서 `make clean && make`와 `./arg --help`가 통과했다. 제품 PTY 회귀 28개와 벤치마크 회귀 111개가 통과했다. 제품 C 회귀는 `tests/test_application_registry.c:1237`의 `test_chrome_wrapper_tools` 단언에서 중단됐다. 실제 `/usr/bin/readlink`, `dirname`, `cat`은 ARM64 ELF였다. 단언 실패 원인은 미확정이다. 로그는 게스트의 `/tmp/arg24-product-test.log`, `/tmp/arg24-pty-test.log`, `/tmp/arg24-bench-test.log`에 있다.
- 실제 X11의 ARG에서 `Balanced (Applied)`와 `arg-agent.slice`·`arg-app.slice`의 관측 가중치 100/100을 확인했다. Run으로 Codex와 Chrome을 시작하고 실제 `Running` 상태 및 각 PID의 `/proc/PID/cgroup`을 Agent·App 관리 scope와 대조했다. 첫 수집은 필수 TUI 관찰 인자 누락으로 측정 시작 전 종료됐으며, 해당 인스턴스 두 개를 `Stop All and Exit`로 정리해 ARG 종료 코드 0을 확인했다. 실패 기록은 게스트 `/tmp/arg24-check/control/trial.json`에 보존했다.
- 두 번째 시행은 CPU `2,4`, Balanced, 주입 지연 150 ms로 실행했다. 검증한 Chrome X11 창에서 포커스·포인터·XTEST 준비를 확인했다. Codex App Server 연결 이후 `agent-ready.json` 대기 마감에 도달해 측정 창을 열지 못했다. 예정은 37회, 발행·신뢰 입력·유효 표본은 0회이며 평균과 P95는 미측정이다.
- 동일 App Server와 `workspaceWrite`, `networkAccess=false`에서 `/usr/bin/true`도 종료 코드 1과 `bwrap: loopback: Failed RTM_NEWADDR: Operation not permitted`를 반환했다. Ubuntu 커널 로그에서 AppArmor의 `unprivileged_userns` 프로필이 `net_admin`을 거부한 기록을 확인했다. Ubuntu 공식 `bubblewrap`과 `apparmor-profiles`를 설치하고 `/usr/bin/bwrap --unshare-user --unshare-net --ro-bind / / /usr/bin/true`로 동일 오류를 재현했다. 전역 사용자 네임스페이스 제한은 `1`이었으며 패키지의 `/usr/bin/bwrap` 전용 프로필은 설치 경로에서 확인했으나 로드되지 않았다. [Codex Linux 샌드박스 요구사항](https://learn.chatgpt.com/docs/sandboxing#prerequisites)
- 두 번째 시행도 제품의 `Stop All and Exit`로 정리했다. `finalize`는 원래 프로세스와 workload scope 및 Controller가 종료됐고 남은 ARG slice가 비어 있음을 확인했다. 게스트 `~/arg24-utm-results/utm-precheck/`에 두 시행 기록과 두 번째 시행의 binding·Chrome 준비·정리 증거, 제품·PTY·벤치마크 회귀 로그를 보존했다.

### UTM AppArmor 조치와 실제 제품 예비 측정

Ubuntu 패키지가 제공하는 `bwrap-userns-restrict`를 `/etc/apparmor.d`에 복사해 `apparmor_parser -a`로 로드했다. `bwrap`과 `unpriv_bwrap`의 커널 상태는 `enforce`였다. 전역 사용자 네임스페이스 제한 값 `1`을 확인했고, `/usr/bin/bwrap --unshare-user --unshare-net --ro-bind / / /usr/sbin/ip -br link`는 `lo`만 표시하고 종료 코드 0을 반환했다. 제품이 실행한 Codex App Server에서도 `workspaceWrite` 및 `networkAccess=false`의 `/usr/bin/true`가 종료 코드 0과 빈 stderr를 반환했다.

프로필 적용 후 준비 중 진단 명령을 시험용 Codex 창에 입력한 세션은 즉시 중단하고 ARG에서 종료했다. 새 세션 한 번은 Chrome 준비 대기 시간이 만료돼 정리했다. 다음 Balanced 양성 대조는 CPU `2,4`에서 5초 워밍업 후 30초 동안 GCC 큐와 Chrome 워커의 진행, CPU 경합, 종료를 확인했다. Agent/App CPU Share는 49.55%/50.45%였고 GCC 작업은 70개 완료, 실패 0개, 완료된 작업 평균 837.88 ms였다. Chrome은 37개 슬롯에서 준비 신호를 확인하지 못해 발행·유효 표본 모두 0개였고, 양성 대조 판정은 실패다. ARG의 첫 Stop All 응답은 `Busy`였고 재요청 후 종료 코드 0과 `cleanup.ok=true`를 확인했다. 기록은 게스트 `~/arg24-utm-results/balanced-smoke/`에 있다.

### UTM 핵심 정책 비교 방법

제품 빌드 `1667fcc060f4b2cc597f73b61de9fe5fa3bce910`과 Ubuntu 24.04.4 LTS ARM64 UTM의 동일 X11 세션을 사용했다. 세 조건 모두 논리 CPU `2,4`, 워밍업 5초, 측정 30초, 입력 간격 800 ms, 지연 주입 0 ms였다. Codex App Server가 독립적인 GCC 큐 두 개를 실행했고 Chrome은 로컬 페이지에서 Web Worker 두 개를 실행했다. Chrome 지연은 XTEST가 발생시킨 신뢰된 클릭의 DOM 핸들러 진입부터 다음 `requestAnimationFrame`까지다. P95는 유효 지연 표본을 오름차순으로 정렬한 뒤 `ceil(0.95 × n)`번째 값을 사용한다.

저장소 루트에서 아래 준비 명령을 조건별로 실행한다. 관리 조건은 `launch --role controller --arg-bin "$arg_bin"` 후 실제 TUI에서 Chrome과 Codex를 Run하고 목표 가중치의 `Applied`를 확인한다. ARG 미적용은 `launch --role agent` 및 `launch --role app`으로 각각 시작한다.

```bash
bench=tests/benchmark/phase_b.py
series=$(mktemp -d /tmp/arg24.XXXXXXXX)
arg_bin=/path/to/arg
condition=app # no-arg, balanced, app
trial="$series/$condition"
python3 -B "$bench" prepare --root "$trial" --cpus 2,4 --host-profile utm-6vcpu \
  --codex-bin "$(command -v codex)" --experiment responsive --condition "$condition" --purpose smoke
```

`ps`와 `xprop -id <XID> _NET_WM_PID`로 시험 인스턴스를 식별했다. 일반 실행의 두 `launch`는 각각 시작을 확인한 뒤 순차로 실행한다. 동시에 시작하면 두 실행기의 Controller 잠금 확인이 충돌할 수 있다. 각 조건에서 다음 명령을 사용했다.

```bash
# ARG 미적용
python3 -B "$bench" run --root "$trial" --exclusive \
  --agent-pid "$agent_pid" --app-pid "$app_pid" --window "$chrome_window" --focus-timeout 180

# Balanced 또는 App 우선
python3 -B "$bench" run --root "$trial" --exclusive \
  --agent-pid "$agent_pid" --app-pid "$app_pid" --window "$chrome_window" --focus-timeout 180 \
  --controller-pid "$controller_pid" --arg-bin "$arg_bin" --monitor-state inactive \
  --note "$tui_evidence"

# 측정 완료와 시험 인스턴스 종료 후
python3 -B "$bench" finalize --root "$trial" --note "$stop_evidence"
```

수집기가 표시한 루프백 주소를 검증한 Chrome 창에서 열고 측정 버튼에 포인터를 유지했다. 관리 조건에서는 `Stop All and Exit`를 사용했다. 일반 실행에서는 Chrome과 Codex 창을 닫고, 남은 App Server와 업데이트 루프가 같은 시행의 `CODEX_HOME`을 사용하는지 확인해 종료했다. 세 시행 모두 `finalize`의 종료 검증을 통과했다. [Issue #24](https://github.com/sys-arg/arg-ubuntu/issues/24)

### UTM 핵심 정책 비교 결과

| 조건 | 커널 가중치 Agent/App | CPU 사용 비중 Agent/App | Chrome 유효 클릭 | Chrome 평균 / P95 | GCC 완료 / 초당 완료 / 평균 소요 |
| --- | ---: | ---: | ---: | ---: | ---: |
| ARG 미적용 | 해당 없음 | 미수집 | 37/37 | 3.91 / 18.30 ms | 70 / 2.33 / 828.69 ms |
| Balanced | 100/100 | 49.49% / 50.51% | 37/37 | 4.66 / 16.80 ms | 72 / 2.40 / 808.37 ms |
| App 우선 | 100/400 | 20.27% / 79.73% | 37/37 | 2.60 / 9.90 ms | 22 / 0.73 / 2,379.27 ms |

세 조건의 Chrome, Codex CLI 및 App Server 바이너리 해시가 각각 일치했다. 유효 클릭은 모두 신뢰된 DOM 입력이었고 누락은 0개였다. 모든 6초 구간에서 Agent와 App의 작업 진행을 확인했고 GCC 실패는 0개였다. CPU 사용 비중은 두 관리 그룹의 합산 CPU 시간 중 각 그룹이 사용한 비율이다. 일반 실행은 역할별 cgroup CPU 카운터를 수집하지 않았다. 두 관리 시행의 Controller는 Monitor 화면을 닫은 상태였다. Controller CPU 사용률은 논리 CPU 1개 기준 Balanced 5.07%, App 우선 4.83%였고 평균·최대 RSS는 두 조건에서 모두 5.15 MiB였다.

App 우선 시행에서는 Balanced 대비 App의 CPU 사용 비중이 29.22%p 높았다. Chrome P95는 16.80 ms에서 9.90 ms로 낮아졌고, 같은 30초 동안 Agent가 완료한 GCC 작업은 72개에서 22개로 줄었다. 조건별 유효 시행은 1회다. UTM의 150 ms 지연 주입 양성 대조는 통과하지 못했고 공식 반복 측정과 독립 검증은 미실시다. 관측값은 이 VM과 이번 단일 시행의 결과다.

게스트 `~/arg24-utm-results/`의 `no2/`, `bal/`, `app-smoke/`에 각각 ARG 미적용, Balanced, App 우선 원본을 보존했다. 각 디렉터리의 `trial.json`은 설정·환경·결과를, `boundaries.jsonl`은 6개 측정 경계를, `responses.jsonl`과 `gcc-*/jobs.jsonl`은 개별 작업을, `cleanup.json`은 종료 확인을 기록한다. 이전 ARG 미적용 시행은 Agent 프로세스 확인 중 중단돼 Chrome 표본 23/37개를 얻었다. 원인은 미확정이며 `no/`에 기록했고 비교표에는 재시행인 `no2/`를 사용했다.
