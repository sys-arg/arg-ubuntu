# PR 예정 · ARG 발표용 성능 측정 도구

## 관련 Issue

- 성능 측정 범위, 실험 순서 및 제품 통합 조건을 확인했다. [#24](https://github.com/sys-arg/arg-ubuntu/issues/24) · [#45](https://github.com/sys-arg/arg-ubuntu/issues/45) · [#46](https://github.com/sys-arg/arg-ubuntu/issues/46) · [12월 5일 준비 요청](https://github.com/sys-arg/arg-ubuntu/issues/24#issuecomment-7375994506)
- 필수 선행은 GitHub에서 모두 `COMPLETED`로 닫힌 상태다. 제품 관측은 실제 Run·Weight·Monitor 연동과 인수 검증에 맞춘다. [#10](https://github.com/sys-arg/arg-ubuntu/issues/10) · [#14](https://github.com/sys-arg/arg-ubuntu/issues/14) · [#16](https://github.com/sys-arg/arg-ubuntu/issues/16) · [#22](https://github.com/sys-arg/arg-ubuntu/issues/22) · [#23](https://github.com/sys-arg/arg-ubuntu/issues/23)

## 구현한 기능

### 독립 형제 scope의 CPU 경합과 유휴 활용

- 동작 — 단일 논리 CPU에 고정한 C 워크로드 두 개를 실행한다. `equal-weight` 대조군 및 제품 정책 함수에서 읽은 세 프리셋을 반복하고, App 유휴 상태도 비교한다. 커널 가중치, CPU 시간, 관측 Share, 이론 Share, 처리량을 남긴다.
- 사용 기술 — `systemd-run --user --scope`, `systemctl --user show`, Linux cgroup v2, `/proc`, `sched_setaffinity`, GCC C11, 단조 시계, 사용자 런타임 디렉터리의 `flock`을 사용했다.
- 핵심 코드 — `tests/benchmark/benchmark.py`의 `phase_a_trial()`과 `measure()`, `tests/benchmark/evidence.py`의 `inspect_pair()`, `tests/benchmark/spin.c`의 `main()`, `tests/benchmark/presets.c`의 `main()`.

### Chrome 반응성 및 컴파일 작업량

- 동작 — 일회용 Chrome 프로필의 로컬 페이지에 CDP 클릭을 보낸다. 평균·P95 응답 지연, 프레임 간격, 시도·실패·누락을 기록한다. 동시에 동일한 GCC 컴파일을 반복해 완료 시간과 처리량을 남긴다. `~/arg-evaluation`의 도구를 읽기 전용으로 검토하고 측정 방법을 적용했다.
- 사용 기술 — Chrome DevTools Protocol의 루프백 WebSocket, DOM `event.timeStamp`, `requestAnimationFrame`, Python 단조 시계와 `subprocess`, GCC를 사용했다.
- 핵심 코드 — `tests/benchmark/chrome_probe.py`의 `collect()`, `tests/benchmark/app.html`의 클릭 이벤트 핸들러, `tests/benchmark/workload.py`의 `compile_jobs()`.

### 실제 제품 관측과 Controller 오버헤드

- 동작 — 실제 일반 실행으로 비교군을 수집하고, ARG의 Run으로 띄울 실험 실행기를 준비한다. 실제 ARG scope와 PID를 확인한 뒤 커널 정책 및 CPU 카운터를 읽고, 관리 중·유휴 Controller의 CPU와 RSS를 기록한다. 작업 순서와 실패를 시행별로 보존하고 그래프용 CSV를 내보낸다.
- 사용 기술 — ARG scope의 `Description`, `InvocationID`, `ControlGroup` 및 `/proc/PID/stat`, Python JSON·CSV 모듈을 사용했다.
- 핵심 코드 — `tests/benchmark/benchmark.py`의 `prepare()`, `observe()`, `idle_controller()`와 `tests/benchmark/results.py`의 `controller_metrics()`, `summarize()`.

## 주요 변경 사항

- [tests/benchmark](../tests/benchmark)에 실행기, 커널·제품 관측, 브라우저 페이지, 원시값 및 그래프용 데이터 변환, 계산 검증을 추가했다.
- [docs/benchmark.md](benchmark.md)에 실험별 전체 명령, 반복 횟수·예상 시간, 지표 분모와 Chrome 지연 범위, 원시값, 제품 연동 조건을 기록했다.

## 독립 리뷰 결함과 회귀 확인

| 결함 | 수정 | 회귀 검증 |
| --- | --- | --- |
| 1 · 실제 경합 미확인 | 양쪽 워커의 완료·PID·affinity·측정 경계·프로세스 CPU 시간과 전체 5구간의 배치를 확인한다. 사용 시간 합은 측정창의 85% 이상을 요구한다. 경합을 확인하지 못하면 이론값·실측 Share를 비교에서 제외한다. | Agent 1,000,000µs·App 0µs·App 0배치와 한 구간만 빠진 사례를 제외했다. 정상 경합과 의도적 App 유휴는 각자의 판정을 유지했다. |
| 2 · Chrome 누락 편향 | 실측 전 고정한 성공률 99%를 모든 조건에 적용한다. 성공 표본의 평균·P95, 예정·성공·실패·누락과 누락률을 보존하고 유효 시행 수·제외 이유를 내보낸다. | 37개 중 1개가 5ms인 P95는 원시 시행에 남았고, 집계의 유효 수는 0이었다. 37개 전부 20ms인 시행의 P95는 비교 가능했다. |
| 3 · 시행 전체 상태에 따른 지표 손실 | 지표별 수집·유효·비교 가능 상태와 실패 시각·영향을 기록한다. CPU 그룹·scope와 Controller CPU·RSS도 독립적으로 판정한다. | GCC가 측정창 이후 실패해도 검증된 CPU·Chrome·GCC 완료 작업을 유지했다. 측정 중 실패는 부하에 의존하는 지표를 비교에서 제외했다. Controller 중간 RSS 표본이 빠져도 유효한 CPU 경계값을 유지했다. |
| 4 · 마감 이후 Chrome 클릭 | CDP 전송·응답에 공통 슬롯 마감을 적용한다. 입력 전달이 불확실하면 후속 입력을 막고, 자신이 띄운 Chrome을 종료하도록 워크로드에 알린다. | press 직후 마감이 지난 사례에서 release와 다음 슬롯을 보내지 않았고, 시행 중단과 후속 누락을 기록했다. |
| 5 · 원시 데이터 손상 전파 | UTF-8·JSON·행/시행 형식을 검증하고 오류 파일·행·유형을 내보낸다. 영향을 받은 값만 집계에서 제외하며 원본을 보존한다. | 잘못된 UTF-8, 잘린 JSONL·trial.json, 잘못된 객체가 함께 있어도 독립 정상 시행과 읽을 수 있는 원시 행을 내보냈다. |
| 6 · 기준과 버전 식별 | Phase A의 `equal-weight`와 Phase B의 `ordinary`를 분리한다. 파일별 SHA-256, 벤치마크 Git SHA, Git 상태, 설정·환경, 제품 SHA와 바이트 해시를 보존한다. | 일반 실행이 직접 하위 프로세스만 생성하는지, 같은 HEAD에서 내용·설정 차이가 있는 시행을 분리하는지, 준비된 소스가 바뀌면 실행을 거절하는지 검증했다. |

정확한 실행 명령, 실측 준비 조건, 반복과 예상 시간, cgroup 계층 차이는 측정 문서에 기록했다. 범위는 기존 미추적 `tests/benchmark/` 9개와 문서 2개다. 독립 리뷰 수정은 Python 수집기·집계·테스트, C 워커 및 두 문서에 있다. [벤치마크 절차](benchmark.md)

## 2차 독립 리뷰 잔여 결함

2차 독립 리뷰는 높음 2건과 중간 2건으로 Request Changes를 판정했다. 기존 6건의 회귀를 유지하고 아래의 수집·집계와 문서 경로를 수정했다.

| 잔여 결함 | 변경 경로 및 판정 | 회귀 결과 |
| --- | --- | --- |
| GCC 로그가 없거나 잘릴 때 워커 종료를 무시 | `benchmark.py`의 `worker_completion()`, `check_worker_windows()`, `collect_gcc()`에서 종료 기록과 작업 로그를 독립적으로 확인한다. 중단 시각을 확인할 수 없으면 사유를 남기고 해당 부하를 전제로 한 지표를 제외한다. | 15초 종료에서 로그 누락·잘림 모두 CPU·P95 비교를 제외했다. 측정창 뒤 종료에서는 CPU·P95를 유지했고, 로그 손상 시 GCC 자체 지표만 별도로 제외했다. |
| App 조기 종료 후 정상 비교 | `benchmark.py`는 Agent·App 종료 시각을 측정창 끝과 대조한다. `workload.py`는 Chrome 종료 감지 시 마지막 생존 확인 시각도 남겨 종료가 경계에 걸리는 경우를 표시한다. | 30.8초 종료와 31초 측정창에서 CPU·GCC 처리량은 기술 통계로 유지하되 비교에서 제외했다. 두 워커의 조기 정상 종료, 경계와 이후 종료, 경계에 걸린 종료 및 기존 `idle`을 검증했다. |
| 재집계에서 중복 Chrome 슬롯 허용 | `results.py`의 `response_validator()`와 `export_responses()`가 수집·재집계에서 같은 슬롯 일정과 ID를 검사하고 재계산값을 수집 통계와 대조한다. 99% 성공 기준을 유지한다. | 37개 정상 행에 복제한 38번째 행, 범위 밖의 슬롯과 잘못된 ID를 검출했다. 정상 시행의 37개 성공은 유지했고 해당 Chrome 비교만 제외했으며 원시 파일을 보존했다. |
| 비교 그래프의 입력 근거 불명확 | `docs/benchmark.md`에 `trials.csv`의 시행별 기술 통계, `summary.csv`의 비교 집계, `metric_validity.csv`의 비교 가능한 시행 점을 명시했다. | 예비·본 측정·양성 대조·집계 명령을 실제 CLI 옵션과 대조하고 Bash 구문을 검사했다. |

## 최종 독립 리뷰 잔여 결함

최종 독립 재검증은 높음 1건과 중간 1건으로 Request Changes를 판정했다. 앞선 리뷰 10건의 회귀 테스트를 유지하고 아래 두 경로를 수정했다.

| 결함 | 수정 | 회귀 결과 |
| --- | --- | --- |
| 종료 가중치 불일치 후 Chrome·GCC의 비교 포함 | `benchmark.py`의 `measure()`에서 관측값과 시작·종료·환경 검증 상태를 별도로 저장한다. `record_trial()`은 실패 복구로 얻은 기술 통계가 있어도 미검증 조건에 종속된 지표를 비교에서 제외한다. `evidence.py`의 `check_pair()`는 바뀐 가중치 값을 오류에 남긴다. | 시작 `100/100`, 종료 `100/400`에서 P95와 GCC 처리량의 값은 보존되고 비교에서 제외됐다. 정상 `100/100` 시행을 같이 내보냈을 때 두 지표 모두 `n=1`, `n_failed=0`이었다. 독립 GCC 오류나 정상 정책 검증 뒤의 독립 오류에는 이미 검증된 Chrome 지표가 비교 가능 상태를 유지했다. |
| 비교 불가 시행의 Chrome 양성 대조 성공 | `benchmark.py`는 양성 대조를 최종 시행 기록에서만 확정한다. `results.py`의 `positive_control_failure()`에서 정책·환경, 워크로드 유지, 시행 상태, 37개 슬롯 성공 및 비교 가능한 P95 기준을 확인한다. 원시 응답이 손상되면 재집계에서도 성공 플래그를 다시 판정한다. | App이 측정창 종료 전에 중단된 37개 150ms 응답은 플래그 0을 기록했다. 정상 대조에서 P95 120ms는 통과했고, 낮은 P95, 누락 슬롯, 정책·입력 검증 실패는 0과 사유를 기록했다. 정상 대조를 저장한 뒤 원시 로그에 중복을 추가한 경우 내보낸 플래그만 0이었다. |

## 실제 Chrome 양성 대조 초기화 실패 후속 수정

- 기존 `/tmp/arg-benchmark.VE7bO7oE/A-chrome-control/001-balanced`의 `app.log`에는 DevTools 리스너가 열렸고 `probe.log`에는 전경 요청 직후 준비 확인이 실패했다고 기록됐다. 시행은 측정창 전 `failed`, 성공 0/37, 누락 37, 양성 대조 0이었다. 변수별 상태가 기록되지 않아 당시 가시성 또는 JavaScript 준비 실패 중 어느 쪽인지 확정할 수 없다.
- 동일 Chrome 158.0.8127.88와 WSLg, CPU 2, 150ms URL을 사용한 격리 진단에서 대상 URL와 문서 URL이 일치했다. `Page.bringToFront` 전후 `complete`·`visible`, `hidden=false`, `arm=function`, 버튼 표시·히트 테스트가 확인됐다. 더 일찍 접속한 진단에서는 `DevToolsActivePort`의 일시적인 빈 상태를 확인했다. 기존 시행은 그 이후의 문서 검사까지 도달했으므로 이 관측으로 기존 실패를 설명할 수는 없다.
- `tests/benchmark/chrome_probe.py`의 `prepare_probe()`와 `connect()`는 20초 단조 시계 마감 안에서 DevTools 포트 기록, 정확한 대상 URL, 페이지 로드·함수·가시성·버튼 준비를 기다린다. HTTP 및 WebSocket 호출도 같은 마감을 적용한다. `tests/benchmark/benchmark.py`의 `measure()`는 프로브와 마감을 공유하고, 실패 시 읽을 수 있는 `probe-readiness.json`의 마지막 관측과 이유를 `trial.json`에 보존한다. 준비 확인 이후에 워밍업을 예약하고 입력 슬롯 검증과 정리 절차는 기존 경로를 유지한다.
- 수정 후 격리 WSLg 진단은 App 준비 관측 뒤 약 0.87초에 `probe-ready.json`을 생성했다. `probe-readiness.json`에 완료된 탐색, 페이지 가시성, `window.arm`과 표시된 버튼을 확인했다. 측정창·응답 로그 없이 격리 브라우저를 종료했다. [새 디렉터리의 양성 대조 실행 명령](benchmark.md#chrome-양성-대조-재실행)
- 보관된 예비 2회와 CPU Share·idle 본 측정 각 12회, 기존 Chrome 실패 기록을 포함한 파일 472개는 이 작업 전후 SHA-256이 같았다. CPU 집계의 수집 지표 396개는 모두 비교 가능이었다. 데이터의 기존 콘텐츠 해시는 `b703b394aba456b4106cb611a99cbd197a698148d88c6f6035131fcbbb870849`이며, 수정 후 소스는 `c79a78f433e6c7a82a27cead102cebe39906483ce62e0b61969c9e6f8341ac59`다. CPU Share·idle의 측정 경로와 ARG 제품 코드는 유지했다.

## 검증 결과

- Ubuntu 24.04.4 LTS WSL2 일반 사용자, Linux `6.18.33.2-microsoft-standard-WSL2`, systemd `255.4-1ubuntu8.19`, GCC 13.3.0, Python 3.12.3. 당시 검증한 `test/24-performance-benchmark`의 HEAD 및 PR #44 병합 SHA는 `fdd3ba961dfa5d77ce5485c90f39e316d7f941b4`였다. 결과 분석 시점의 로컬 `origin/dev`와 원격 `dev`는 모두 `3340716fe1082f698357d6051c6af4fadcfc51aa`다. #10·#12·#14는 `CLOSED / COMPLETED`다.
- `git archive origin/dev`로 별도 임시 트리를 만들고 `pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c`와 `make clean && make`를 수행했다. C 제품 빌드는 경고 없이 통과했다. 2차 독립 리뷰의 환경 제한 항목은 State I/O 관련 `test_application_registry`, `test_arg_policy`, `test_state_io`, LeakSanitizer와 사용자 systemd 접근이었다. 이번 샌드박스 실행의 `make -f tests/Makefile test`는 첫 Registry 테스트에서 중단됐다. 일반 사용자 권한으로 재실행해 해당 3개를 포함한 C 11개, Python PTY 24개와 `./arg --help`를 확인했다.
- `PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tests/benchmark -v`로 벤치마크 43개가 통과했다. 독립 리뷰 결함 12건의 회귀를 포함한 기존 32개와 새 초기화 회귀 11개를 실행했다. 즉시 준비, 탐색·함수 지연, 가시성 전환, 함수·가시성 시간 초과, URL 불일치, 연결 종료, 마감 시점 응답, 빈 포트 파일, HTTP 마감, 수집기 실패 기록과 정리를 확인했다. 준비 실패에는 시작 마커가 없고 수집기는 워밍업을 예약하지 않았다.
- `gcc -std=c11 -Wall -Wextra -Werror -fanalyzer -c`로 `spin.c`, `presets.c`, `policy_manager.c`를 검사했다. `-fsanitize=address,undefined -fno-omit-frame-pointer -no-pie`로 다시 빌드하여 모의 시계 5구간의 배치·CPU 카운터, 잘못된 시간 범위 거절과 실제 정책 프리셋을 확인했다. `ASAN_OPTIONS=detect_leaks=1:halt_on_error=1` 검사는 샌드박스의 스레드 검사 제한에 막혔으며, 일반 사용자 권한에서 동일 검사로 LeakSanitizer까지 통과했다.
- 읽기 전용 `python3 tests/benchmark/benchmark.py preflight`는 샌드박스에서 사용자 D-Bus 연결이 거부됐고 일반 사용자 권한에서 사용자 D-Bus와 CPU controller 제공을 확인했다. Python 컴파일, `node --check`, 문서의 `bash -n`, `git diff --check` 및 미추적 파일별 whitespace 검사를 수행했다.
- GitHub의 #24·#45·#46과 #10·#12·#14·#22·#23을 수정 전후 읽고, 원격 `dev` 기준으로 미추적 파일을 포함한 변경 범위를 대조했다. 초기화 대기 수정 단계에서는 격리한 Chrome 초기화까지만 확인했다.

## Chrome scope 이탈 및 준비 마감 재검증

- 같은 Chrome 명령·격리 프로필로 이탈을 재현했다. 메인 PID 208104는 PPID 208102를 유지하며 예상 App scope에서 `app.slice/app-com.google.Chrome-208104.scope`로 이동했다. 사용자 D-Bus에서 `GetConnectionUnixProcessID`로 확인한 `StartTransientUnit` 발신 PID도 208104였으며 요청의 `PIDs`에는 208104만 있었다. 렌더러·GPU는 원래 scope에 남았다. 이 요청은 Chrome 158의 XDG Desktop Portal 초기화 코드와 일치한다. [Chromium 158의 구현](https://raw.githubusercontent.com/chromium/chromium/158.0.8127.88/components/dbus/xdg/systemd.cc)
- `workload.py`에서 격리 Chrome의 시작 시각을 기록한다. `evidence.py`는 런처의 소속, Chrome 메인 PID·PPID·시작 시각·격리 프로필, 두 Unit의 InvocationID 및 실제 `cgroup.procs`를 대조한다. `benchmark.py`는 Phase A의 Chrome App scope에 한해 `Delegate=yes`를 설정한다. 목적지로 검증된 이 scope에 사용자 systemd로 재편입하고, 동일한 scope에서 신원이 확인된 Chrome 트리의 스레드에 CPU affinity를 맞춘다. 실제 GPU 보조 스레드가 CPU 0–19 mask를 갖는 경우를 관찰했고, 수정 후 검증한 스레드는 CPU 2에 고정됐다. 워밍업 예약 전·측정 시작·종료 및 측정 중 약 1초 간격으로 재검증하며 실패를 기존 정책 종속 지표 제외 경로에 전달한다. [systemd 255의 재편입 구현](https://raw.githubusercontent.com/systemd/systemd/v255/src/core/dbus-unit.c)
- `chrome_probe.py`는 준비 파일의 발행 전후를 같은 20초 마감으로 검사한다. `benchmark.py`는 파일과 최종 관측 기록의 완료 시각을 대조하고 발행·수락 시각까지 검사한다. 마감 실패에서 프로브를 종료하고 회수한 뒤 `probe-readiness.json`의 상태를 `failed`로 확정한다. 마지막 단계, `page is hidden` 등 기존 사유와 페이지 값을 보존한다.
- `PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tests/benchmark -v`의 58개가 통과했다. 기존 43개에는 앞선 독립 리뷰 12건의 회귀가 포함된다. 신규 15개에서 Chrome 메인·자식과 런처 소속, 외부 PID 재편입 거절, 스레드 affinity, 준비·측정·종료 시 이탈과 정리, 20.020초 발행·20.030초 수락·기존 늦은 파일 거절, 정상 발행·수락 및 최종 실패 기록을 확인했다.
- 수정 후 격리 WSLg GUI 진단의 App `cgroup.procs`에서 Chrome 메인 210077, GPU 210123, 렌더러 210159·210170·210171·210195·210196·210197과 Network·Storage 프로세스를 확인했다. 실제 Chrome CDP의 프로세스 목록과 커널 소속·CPU 2를 대조했다. Agent·App은 공통 부모 `argbench089a6d2f3b474fdd.slice` 아래 형제였고 두 scope 모두 `cpu.weight=100`, `cpu.max=max 100000`이었다. 페이지는 `complete`·`visible`이었으며 시작 대비 준비 완료 777.113ms, 발행 777.357ms, 수락 804.861ms로 20초 마감을 충족했다. 수정 경로와 재편입 생략 대조 모두 브라우저 및 임시 Unit을 정리했고 `window.json`, 클릭 표본, GCC 작업 로그가 없었다. 진단의 상세 증거는 `/tmp/arg24-scope-verified.LKAsHcwi`에 있다.
- 변경 후 `git archive origin/dev`의 격리 트리에서 의존성 확인, `make clean && make`, 경고 검색, `make -f tests/Makefile test`, `./arg --help`를 시행했다. C 11개와 Python PTY 24개가 통과했다. `gcc -std=c11 -Wall -Wextra -Werror -fanalyzer`와 `-fsanitize=address,undefined` 검사, LeakSanitizer까지 통과했다. 샌드박스의 State I/O, LeakSanitizer, 사용자 D-Bus 제한은 일반 사용자 권한에서 같은 검사를 재실행해 확인했다. `preflight`, Python·JavaScript·Bash 구문, CLI 인자, `git diff --check` 및 미추적 파일별 검사를 마쳤다. GitHub에서 #24·#45·#46, 선행 및 관련 이슈를 재조회했고 원격 `dev`는 `fdd3ba961dfa5d77ce5485c90f39e316d7f941b4`였다.
- 기존 CPU Share·idle 결과와 실패한 Chrome 시행을 포함한 파일 472개의 해시가 일치했다. 기존 CPU 결과는 실제 사용한 콘텐츠 해시를 유지한다. 수정 후 Chrome 양성 대조 전체 및 반응성 본 측정과 Phase B 실측은 미실시다. Phase B의 앱 실행·소속 확인 책임은 #17, 제품 상태·오류 연동은 #22에 있다. 실제 제품 Chrome에서 이탈이 확인될 때 #20 재편입이 필요하다. [#17](https://github.com/sys-arg/arg-ubuntu/issues/17) · [#22](https://github.com/sys-arg/arg-ubuntu/issues/22) · [#20](https://github.com/sys-arg/arg-ubuntu/issues/20) · [새 경로로 양성 대조 실행](benchmark.md#chrome-양성-대조-재실행)

## Chrome·GCC 실측 후 systemd 정리 경쟁 수정

- `~/arg-benchmark-results/phase-a.QrnFp2jD/A-responsive/002-equal-weight`는 Chrome 37/37, P95 18.6ms, GCC 39개 및 1.3 jobs/s를 기록했다. 시작·종료·환경 검증이 `passed`였고 수집된 22개 지표가 비교 가능했다. App 워커 완료 파일은 12월 4일 16:19:08.663 KST에 쓰였고 사용자 systemd 저널은 16:19:08.746에 해당 App scope의 사용량 정산, 16:19:08.764에 상위 slice 제거를 기록했다. 원본 `cleanup_errors`에는 같은 App scope에 대한 `Unit … not loaded`가 있다. 사후에 App과 외부 Chrome Unit은 `LoadState=not-found`, `ActiveState=inactive`였고 cgroup도 없었다. 이 증거는 자동 수거 경쟁과 일치하며 원 시행의 개별 StopUnit 호출 시각은 남아 있지 않다. 같은 경쟁을 후속 WSLg에서 실제 systemd 응답으로 재현했다.
- `tests/benchmark/benchmark.py`의 `stop_scope()`는 시작 시 읽은 Unit 및 실행 로그의 소유 정보와 `InvocationID`를 대조하고, cgroup을 검사한 뒤 정지 직전에 재확인한다. `not loaded`에서 정확한 Unit이 `not-found`이고 기존 cgroup이 사라졌을 때만 계속한다. Phase A는 직접 자식을 회수하고 저장한 PID·시작 시각으로 잔류를 확인하며, 별도 Chrome 데스크톱 scope는 조회만 한다. 비활성 암시적 slice 정의와 실제 실행·cgroup을 구분한다. `record_trial()`의 `partial` 처리와 `phase_a()`의 정리 실패 시 일정 중단 계약을 유지했다. `tests/benchmark/test_benchmark.py`의 정리 회귀가 숨어 있는 실제 잔류, 소유권 교체 또는 조회 오류에 성공을 부여하지 않는지 확인한다.
- 새 WSLg 진단 `/tmp/arg24-clean-wslg-final.8xVv6LSl`에서 실제 GUI 초기화 뒤 원래 App 런처만 종료시켜 두 경로를 재현했다. 첫 경로에서 `systemctl`은 실제로 `Unit … not loaded`를 반환했고 정리 오류 없이 마쳤다. 두 번째 경로에서는 이미 제거된 App scope에 정지 요청을 보내지 않았다. 두 경로 모두 Agent·App scope, 상위 slice와 외부 Chrome scope의 cgroup 및 추적한 Chrome 프로세스가 남지 않았다. 측정창, 클릭·GCC 표본은 생성되지 않았다.
- 고정 `fdd3ba961dfa5d77ce5485c90f39e316d7f941b4`에서 의존성 검사, 경고 없는 `make clean && make`, `make -f tests/Makefile test`, `./arg --help`를 통과했다. 일반 사용자 환경의 전체 C 11개와 Python PTY 24개, `PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tests/benchmark -v`의 기존 58개와 신규 정리 회귀 10개가 통과했다. GCC `-fanalyzer -Wall -Wextra -Werror`, ASan·UBSan·LeakSanitizer, 사용자 systemd `preflight`, Python·JavaScript·Bash 구문, 문서 CLI 인자 및 미추적 파일별 whitespace 검사를 수행했다. 샌드박스에서 제한받은 State I/O, LeakSanitizer, 사용자 D-Bus 검사는 일반 사용자 환경에서 완료했다. Issue #24와 필수 선행 이슈를 수정 전후 확인했고 원격 `dev`는 `3340716fe1082f698357d6051c6af4fadcfc51aa`였다. 작업 HEAD는 고정했다.
- 변경 파일은 `tests/benchmark/benchmark.py`, `tests/benchmark/test_benchmark.py`, `docs/benchmark.md`, `docs/PR-pending-24.md`다. 실행 코드 해시는 `7c9ace9730100cd460f9e69d4f731580e64324fa4dc19ea90b605064aba6bd04`에서 `16109d7282467b2787bf0aed974adaf041b6774d829dc7feb0b8119667b9bfc2`로 바뀌었다. 기존 결과 파일 1,485개와 심볼릭 링크 9개는 일치했고 기존 `002`는 `partial`을 유지했다. CPU Share·idle 재측정, 새 양성 대조 및 반응성 12회는 미실시다. 독립 리뷰에서는 `not loaded` 재조회가 실제 잔류·동일 이름의 다른 실행과 구분되는지, 남은 일정 중단 조건이 유지되는지 확인한다. [재개 명령](benchmark.md#chrome-양성-대조-재실행)

## 정리 수정의 독립 리뷰 후속 조치

- 기존 코드는 `InvocationID` 조회와 이름 기반 `StopUnit`을 별도로 수행했다. 마지막 조회 뒤 이름이 다른 실행에 재사용되면 그 실행에 정지 요청이 전달될 수 있었다. 부모 slice의 PID와 하위 cgroup을 읽는 두 단계 사이에 디렉터리가 제거되면 `FileNotFoundError`가 최종 검증을 건너뛰었다. systemd 255의 `StopUnit`과 Unit `Stop` 호출에는 특정 `InvocationID`를 조건으로 줄 수 없다. [systemd 255 Manager API](https://github.com/systemd/systemd/blob/v255/src/core/dbus-manager.c) · [Unit API](https://github.com/systemd/systemd/blob/v255/src/core/dbus-unit.c)
- `benchmark.py`의 `start_trial_slice()`는 `StopWhenUnneeded=yes`인 임시 부모와 별도 준비용 서비스를 만든다. 서비스는 측정 slice 밖에서 부모를 유지하고 두 scope 시작 뒤 종료한다. `finish_phase_a()`는 이름과 object path를 이용한 정지 요청을 보내지 않는다. 정상 완료 시 자식 회수와 자동 수거를 확인하고, 예외 시 실행 직후 얻은 직접 자식의 pidfd에만 `SIGTERM`을 한 번 전송한다. `pending_unit()`은 부모 PID 또는 하위 cgroup을 읽다가 경로가 사라져도 Unit 상태와 cgroup inode를 다시 확인한다. 하나의 10초 기한에 하위 scope와 원래 PID·시작 시각, 외부 Chrome scope의 부재까지 확인한다. `evidence.py`는 이 기한을 systemd 조회의 timeout에도 적용할 수 있게 했다.
- 새 회귀 7개와 기존 68개를 포함해 `PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tests/benchmark -v` 75개가 통과했다. 모의 검증은 마지막 조회 뒤 교체된 Unit에 정지 요청이 가지 않는지, 부모 PID·하위 항목 조회 중 사라짐과 재생성이 구분되는지, 하위 및 원래 PID 잔류, 조회 실패, 10초 타임아웃을 확인했다. 정상적인 자동 수거 뒤에는 다음 시행을 진행하고, 실제 정리 실패는 기존대로 일정을 중단한다.
- WSLg의 `~/arg-benchmark-results/cleanup-review2.lSEy0xwp`에 실제 Chrome 준비와 종료를 관측한 `normal`, `failure`, `residue` 진단의 원시 로그와 저널을 보존했다. 정상 종료와 초기화 실패 경로에서 두 scope·부모 slice·준비 서비스·Chrome 데스크톱 scope가 자동 수거됐다. 잔류 경로는 원래 Agent PID 15079와 그 scope·부모 cgroup을 10초 후에도 확인해 실패했고, 실험용 Agent를 해제하자 자동 수거됐다. 외부 세션의 Unit 교체는 모의 입력으로만 검증했다. 진단은 측정창, 클릭 및 GCC 작업 로그를 생성하지 않았다.
- 고정 HEAD에서 `pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c`, 경고 없는 `make clean && make`, `make -f tests/Makefile test`, `./arg --help`를 확인했다. 일반 사용자 권한에서 C 11개와 Python PTY 24개를 통과했다. GCC `-fanalyzer -Wall -Wextra -Werror`, ASan·UBSan·LeakSanitizer, Python·JavaScript·Bash 구문 검사, 공백 검사, 미추적 파일을 포함한 전체 변경 검토 및 사용자 systemd `preflight`를 마쳤다. 샌드박스에서 제한된 State I/O와 LeakSanitizer는 일반 사용자 권한으로 재실행했다. #24·#45·#46과 필수 선행·관련 이슈 및 PR #47의 실제 규칙 diff를 대조했다. [MVP 개발 규칙 PR #47](https://github.com/sys-arg/arg-ubuntu/pull/47)
- 변경 파일은 `tests/benchmark/benchmark.py`, `tests/benchmark/evidence.py`, `tests/benchmark/test_benchmark.py`, `docs/benchmark.md`, `docs/PR-pending-24.md`다. 변경 전 해시는 `16109d7282467b2787bf0aed974adaf041b6774d829dc7feb0b8119667b9bfc2`, 변경 후 해시는 `4b23f2f69b4646f9dfee5132c7addce820c4667c8b2b367dae9b52bc703c8e27`이다. 기존 자료의 일반 파일 1,485개 및 심볼릭 링크 9개는 일치했고 `002-equal-weight`의 `partial`을 보존했다. 기존 CPU 자료의 재집계 CSV 7개는 원본과 바이트 단위로 일치했다. 이번 코드의 양성 대조 전체와 본 측정은 미실시다. 다음 독립 리뷰는 준비 서비스가 부모를 유지하는 동안의 시작 실패, pidfd 종료의 소유권, 부모 제거 중 하위·PID 잔류와 일정 중단을 확인한다.

## 초기화 실패 이후 정리 조기 종료 수정

- 스냅샷 없는 Portal scope와 준비 서비스·부모 slice를 기존 코드가 즉시 소유권 오류로 처리했다. `benchmark.py`의 `cleanup_unit()`과 `cleanup_observation()`은 예상 transient Unit과 cgroup을 읽기 전용으로 확인하고, 스냅샷 부재 시 중간 관측의 `InvocationID`와 cgroup inode로 교체를 검출한다. `app-ready.json`에서 격리 Chrome의 PID·시작 시각을 읽고, 재편입 전에 실패하면 원래 브라우저 트리도 확인한다. 스냅샷 없는 cgroup의 구성원을 원래 프로세스로 편입하지 않는다.
- `start_trial_slice()`의 준비 서비스는 대기가 반환되기 전에 `slice-ready`에 PID·시작 시각·`InvocationID`를 원자적으로 남긴다. `finish_phase_a()`는 서비스 PID와 시작 시각을 확인하고, 준비 서비스·부모 slice·하위 scope 및 원래 프로세스의 부재를 기존 10초 절대 마감 내 검증한다. `pidfd_open()` 실패 시 이미 시작한 런처는 회수·관측 대상에 남는다. 안전한 핸들이 없으면 신호를 보내지 않으며, 잔류나 확인 불가를 `cleanup_errors`로 남겨 후속 시행을 중단한다. 초기화 오류는 정리 결과와 별도로 유지된다.
- 실제 WSLg의 `~/arg-benchmark-results/cleanup-init-review.OZHetGrQ`에 `setup`, `chrome`의 원시 로그를 보존했다. `slice-ready` 이후 준비 대기 반환 직전과 `app-ready.json` 이후 Portal scope가 활성인 상태에서 각각 오류를 주입했다. 주입부터 반환까지 0.09초와 0.22초였으며 두 경로에서 Unit 실행, cgroup과 원래 PID가 모두 사라졌다. 초기화 `failed`는 유지됐고 정리 오류 없음을 확인했다. Chrome 경로의 종료 신호 두 개는 원래 직접 자식 pidfd에만 전달됐다. 측정창, 클릭 또는 GCC 작업은 생성하지 않았다. `EMFILE`, 신호 전달 실패, 동일 이름 교체와 실제 잔류는 안전한 모의 입력으로 검증했다.
- 의존성 검사, 경고 없는 `make clean && make`, 고정 HEAD의 `make -f tests/Makefile test`와 `./arg --help`를 통과했다. C 11개, Python PTY 24개 및 `PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tests/benchmark -v` 82개가 통과했다. 기존 75개와 신규 7개에서 Portal·준비 서비스 자동 수거, 교체·잔류, 10초 제한, pidfd 오류와 초기화 실패 보존을 확인했다. GCC `-fanalyzer -Wall -Wextra -Werror`, ASan·UBSan·LeakSanitizer, Python·JavaScript·Bash 구문, 공백 검사, 미추적 파일 전체 검토, 일반 사용자 systemd `preflight`를 완료했다. State I/O와 LeakSanitizer는 샌드박스 제한을 확인한 뒤 일반 사용자 권한에서 재실행했다. 최신 Issue 및 PR #47의 실제 규칙 diff를 다시 대조했다. [MVP 개발 규칙 PR #47](https://github.com/sys-arg/arg-ubuntu/pull/47)
- 변경은 `tests/benchmark/benchmark.py`, `tests/benchmark/test_benchmark.py`, `docs/benchmark.md`, `docs/PR-pending-24.md`에 있다. 변경 전 해시는 `4b23f2f69b4646f9dfee5132c7addce820c4667c8b2b367dae9b52bc703c8e27`, 변경 후는 `d751a0f49dee7a8128a69d396555d8daba6f680aba2d62645ae68f018fb84d24`다. 기존 일반 파일 1,485개와 링크 9개 및 `002-equal-weight`의 `partial`을 보존했다. CPU Share·idle CSV 7개는 새 경로 재집계에서 바이트 단위로 일치했다. 독립 리뷰에서는 초기화 실패와 실제 잔류의 구분, 준비 마커의 식별 정보, pidfd가 없는 런처의 후속 시행 차단을 확인한다. 이 수정 단계의 WSLg 검증은 초기화·정리 진단까지였다. 같은 코드의 후속 Chrome 양성 대조와 본 측정은 아래에 기록했다.

## Phase A 실측 결과와 발표 자료

- 독립 리뷰 최종 판정은 Approve였다. CPU Share·idle 예비 시행 2회는 성공했으며, 공식 비교에는 CPU Share 12회와 idle 12회만 사용했다. 두 실험은 `phase-a.QrnFp2jD`의 기존 자료이며 콘텐츠 SHA-256은 `7c9ace9730100cd460f9e69d4f731580e64324fa4dc19ea90b605064aba6bd04`다. 최신 Chrome·GCC 본 측정 12회와 별도 양성 대조 1회는 `phase-a-responsive.FTsVpwxC`, 콘텐츠 SHA-256 `d751a0f49dee7a8128a69d396555d8daba6f680aba2d62645ae68f018fb84d24`에서 읽었다.
- 두 자료 모두 실측 기준 HEAD는 `fdd3ba961dfa5d77ce5485c90f39e316d7f941b4`다. 분석 시 `git rev-parse HEAD origin/dev`와 GitHub 원격 조회에서 로컬 추적 참조 및 원격 `dev`가 `3340716fe1082f698357d6051c6af4fadcfc51aa`임을 확인했다. 이 참조를 실측 기준 SHA와 구분하도록 환경 표기를 수정했다.
- 공식 본 측정 36회 및 양성 대조 1회가 모두 `ok`였으며 지표 행 683개가 전부 유효하고 비교 가능했다. 본 측정의 Chrome 응답은 444/444, 실패와 누락은 각 0개였다. GCC 창 내부 완료는 480개, 실패는 0개, 경계 작업은 24개다. 양성 대조는 37/37, 평균 154.792 ms, P95 159.400 ms, 최종 플래그 1이었다. 이전 중단 실행 `002-equal-weight`의 `partial`을 보존했다.
- 지속 경합의 정책별 평균 Share는 이론 배분과 최대 0.0064%p 차이였다. App 유휴 시 Agent 활용률은 약 96.1–96.3%였다. Chrome Weight to App의 P95는 Balanced 대비 −6.30%, Weight to Agent는 +32.82%였다. 네 정책의 GCC 처리량 평균은 1.333 jobs/s였다. 실험별 결과와 SD, 완료 시간, 비교 기준 및 한계는 결과 문서에 정리했다. [Phase A 실측 결과](benchmark.md#phase-a-실측-결과)
- 동작 — `tests/benchmark/plot_phase_a.py`의 `audit_archive()`가 지정된 Phase A 원시 시행과 재집계 CSV를 대조하고, `write_figures()`가 발표용 그림 8개를 SVG 및 300 DPI PNG로 생성한다. `figure-data.csv`와 `verification.json`은 시각화 값과 입력 출처를 기록한다. 기존 측정 절차는 유지했다.
- 사용 기술 — Python 3 표준 라이브러리로 통계와 SVG를 생성하고 기존 librsvg·Cairo·GObject 공유 라이브러리로 PNG를 렌더링했다. 신규 패키지 설치는 없었다. 코드와 문서 외 결과물은 `/home/peter/arg-benchmark-results/phase-a-report.2026-12-05`에 저장했다. [그래프 재현 명령](benchmark.md#그림과-재현-명령)

## 결과 정리 검증

- `git archive HEAD`의 격리 트리에서 `pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c`, 경고 없는 `make clean && make`, `make -f tests/Makefile test`, `./arg --help`를 확인했다. C 11개와 Python PTY 24개가 통과했다. 샌드박스에서 최초 State I/O 테스트가 중단돼 같은 격리 트리에서 일반 사용자 권한으로 재실행했다.
- `python3 -B -m unittest discover -s tests/benchmark -v`의 벤치마크 82개가 통과했다. GCC `-std=c11 -Wall -Wextra -Werror -fanalyzer` 및 기존 경계 시나리오의 ASan·UBSan·LeakSanitizer를 확인했다. LeakSanitizer와 사용자 systemd `python3 -B tests/benchmark/benchmark.py preflight`는 각각 샌드박스 ptrace·D-Bus 제한을 확인한 뒤 일반 사용자 권한에서 완료했다.
- Python 컴파일, JavaScript `node --check`, 문서 명령 `bash -n`, 전체 변경 및 공백 검사를 통과했다. `plot_phase_a.py`를 별도 출력 경로에 재실행한 뒤 `diff -qr`로 산출물의 바이트 일치를 확인했다. 8쌍의 파일, 300 DPI 메타데이터, 그림 데이터 78개 집계와 문서의 평균·표본 SD·단위를 대조했다.
- 원시 시행에서 다시 만든 CSV가 두 자료의 원본 CSV 14개와 바이트 단위로 일치했다. 수정 전후 CPU 자료 일반 파일 1,485개와 링크 9개, Chrome 자료 일반 파일 4,465개와 링크 39개의 SHA-256과 링크 대상을 각각 대조해 일치를 확인했다. 결과물을 작성한 뒤 측정 소스의 해시도 그대로였다.
- #24·#45·#46, 필수 선행 #10·#14, 관련 통합 이슈 및 PR #47의 실제 규칙을 결과 해석과 변경 범위에 대조했다. 이번 결과 정리에서 실측을 재실행하지 않았다. Phase B와 Controller CPU·RSS는 미측정이며, 실제 Run·Weight·Monitor 경로 및 Ubuntu·WSLg 제품 인수 검증을 기다린다. [#22](https://github.com/sys-arg/arg-ubuntu/issues/22) · [#23](https://github.com/sys-arg/arg-ubuntu/issues/23) · [PR #47](https://github.com/sys-arg/arg-ubuntu/pull/47)

## Phase B 작업 중단 체크포인트

- 작업 브랜치는 `test/24-performance-benchmark`다. 제품 HEAD와 로컬 `origin/dev`는 `1667fcc060f4b2cc597f73b61de9fe5fa3bce910`이다. GitHub에서 #24, #46, PR #54와 #10·#14 Closed·Completed를 확인했다. 이전 동기화와 stash 복원 작업을 반복하지 않았다.
- 이번 구현에서 추가한 파일은 `tests/benchmark/phase_b.py`, `phase_b_host.py`, `phase_b_input.py`, `phase_b_page.html`, `phase_b_work.py`, `test_phase_b.py`다. 기존 `docs/benchmark.md`에는 착수 검증 단계에서 작성한 계획이 있다. 이번 작업에서 제품 소스와 기존 Phase A 측정·집계·그래프 코드는 수정하지 않았다. Phase A 원시값·CSV·그래프·백업에 쓰기 작업을 하지 않았다.
- `phase_b.py`에 `prepare`, `launch`, `run`, `confirm`, `finalize`, `select`, `summarize` 초안을 작성했다. 다중 CPU 값, CPU 가중치와 scope의 읽기 전용 확인, 5구간 진행·CPU pressure 기준, 고정 정책 전환, 종료 재확인, Controller CPU/RSS, 집계 제외를 연결했다. `phase_b_work.py`는 C 워커와 독립 GCC 작업 큐를 준비한다. `phase_b_input.py`와 HTML은 루프백 페이지, Web Worker 부하, X11 XTEST 후보 경로와 신뢰된 DOM click부터 다음 RAF까지의 표본을 구현했다. 통합 동작은 미확정이다.
- 격리 디렉터리 `/tmp/arg24-phase-b-impl-product.guxvEbk4`에서 최신 HEAD의 경고 없는 클린 빌드와 C **17/17**, Python PTY **28/28**을 확인했다. State I/O는 샌드박스에서 중단돼 일반 사용자 재실행으로 완료했다. 이 구현의 신규 단위 테스트 **15/15**가 통과했다. 기존 82개를 포함한 통합 재실행, 전체 구문·공백 검사, 정적 분석·sanitizer, Phase A CSV·그림의 구현 후 재현성 확인은 남았다.
- 실제 Run에서 Codex CLI 0.172.0과 Chrome, 두 실제 관리 scope를 확인했다. 격리 WSLg 창에는 X11 입력 포커스가 없었고 루트 active window가 0이었다. Codex TUI의 무해한 로컬 `!touch`가 성공했다는 증거와 제품 Chrome의 trusted XTEST 표본은 확보하지 못했다. 자동화 도구가 다른 창으로 입력하는 방식은 사용하지 않는다.
- 다음으로 검토할 Codex 전달 경로는 설치본의 `command/exec`다. 설치본의 JSON 스키마에 해당 메서드가 있고, 격리 `CODEX_HOME`의 App Server 소켓에서 확인한 peer도 동일 ARG Agent scope였다. peer 실행 경로에 별도 daemon 버전 0.174.0이 관측됐다. UNIX 소켓은 HTTP Upgrade 후 WebSocket 프레임을 요구한다. 중단 시점의 raw JSON 연결은 reset됐으며 프록시 시도에서 성공 응답을 받지 못했다. 연결, peer 증명, 실제 GCC 자식의 소속·affinity 검증은 구현·재검증이 필요하다. [Codex App Server 계약](https://github.com/openai/codex/tree/main/codex-rs/app-server)
- 실제 C/C Share는 제품 App Run의 안전한 네이티브 C 워커 전달 경로가 확인될 때까지 미구현이다. 현재 제품 실험 초안의 Share는 Codex C 워커와 실제 Chrome Web Worker 조합이며 기존 Phase A C/C 실험과 데이터 출처를 구분한다.
- 다음 단계는 Agent 공식 로컬 전달을 구현·확인하고 활성 WSLg 좌석에서 Chrome의 포커스·가시성·실제 입력·37슬롯 양성 대조를 검증하는 것이다. 다중 CPU에서 renderer와 GCC 자식의 소속·affinity, 일반 실행에서 빈 slice와 잔류 구분, 정책 전환, Controller 표본, 종료 실패 보존, 집계·선택까지 통합 점검한다. 공식 사전 실험, 본 실험 및 독립 검증은 시작하지 않았다.

재부팅 후에는 아래 명령으로 작업 상태와 기존·신규 테스트를 먼저 확인한다. `prepare`와 `run`은 위 미완료 경로를 확인하기 전까지 공식 실험에 사용하지 않는다.

```bash
cd /home/peter/arg-ubuntu-benchmark
git status --short --branch --untracked-files=all
git rev-parse HEAD origin/dev
python3 -B tests/benchmark/phase_b.py --help
python3 -B -m unittest discover -s tests/benchmark -v
git diff --check
```

구현 검증이 끝난 후 실측 도구를 다시 검토할 때는 `phase_b.py prepare --purpose smoke`에서 시작한다. 독립 검증 전에는 `pilot`·`main`을 실행하지 않는다. 이전 시험의 `/tmp/arg24-b-live-6udv9l4l`와 빌드 디렉터리는 WSL 재시작 후 유지되지 않을 수 있다.

종료 요청 당시 격리 Controller PID 58332, Codex PID 58364, Chrome PID 58451의 시작 시각과 두 scope의 InvocationID·ControlGroup을 대조했다. 제품 TUI의 `Stop All and Exit`로 종료했고 Controller 코드는 `0`이었다. 확인한 원래 PID 및 격리 Codex daemon의 잔류는 0건이었다. 두 scope는 `not-found / inactive`였고 이전 cgroup 경로와 시험 Chrome 프로필은 제거됐다. 기존 상위 `arg.slice`·`arg-agent.slice`·`arg-app.slice`는 모두 `populated 0`으로 확인했다. 원시 확인 기록은 `/tmp/arg24-b-live-6udv9l4l/checkpoint-cleanup.json`이다.

## Phase B 구현 재개와 검증

- 제품 HEAD `1667fcc060f4b2cc597f73b61de9fe5fa3bce910`, PR #54 및 #10·#14 완료를 재확인했다. 위 중단 체크포인트의 제품 C 17/17·PTY 28/28을 재사용했다. 같은 HEAD의 smoke용 clean build에서 바이너리 SHA-256 `4208a3776cd3948f131ad825e5ac454bf5d58f0d01dc11bcb35b603ac3ab6f4c`가 일치했다.
- `tests/benchmark/phase_b_agent.py`의 `LocalAgent`와 `bind_worker()`는 실제 제품 Codex의 격리 UNIX peer 및 샌드박스 PID와 호스트 PID를 대조한다. `phase_b_gcc_guard.c`와 `phase_b_work.py`는 각 GCC 하위 명령을 시작할 때 CPU mask·cgroup을 확인하고 경계·실패 작업을 기록한다.
- `phase_b.py`, `phase_b_host.py`, `phase_b_input.py`, `phase_b_page.html`, `test_phase_b.py`에는 실험 준비·수집·정리, renderer 및 실제 GUI 소속, 다중 CPU와 경쟁 판정, 마감이 있는 X11 창 입력, 선택·양성 대조·요약 조건을 구현했다. 전체 사용법과 현재 제약은 측정 문서에 기록했다. [Phase B 실제 제품 수집기](benchmark.md#phase-b-실제-제품-수집기)
- 실제 Agent 단독 2 CPU 합성 부하 스모크 `/tmp/arg24b.6MmNDKkA/b2`에서 로컬 Codex `command/exec` 종료 0, 호스트 PID 대조 및 CPU 2와 4의 각 GCC 큐 9개와 `cc1`·`as` 배치 근거를 확인했다. 두 큐 전체에서 4초 창 안의 완결 작업은 10개였으며 Controller CPU·RSS도 관측했다. 시행 전체가 `ok`였고 종료 확인도 통과했다.
- 실제 Chrome 스모크 `/tmp/arg24b.6MmNDKkA/c4`는 Chrome PID·소속·창과 격리 루프백 페이지를 확인했다. 페이지 가시성은 true였고, DOM과 X11 초점은 false였다. 측정창 및 trusted 클릭 표본이 생성되지 않았으며 실패 기록과 정리 결과를 보존했다. 제품 Chrome의 37슬롯 양성 대조, 전경 입력과 반응성 비교, 실제 합성 C/C, 공식 Phase B는 미실시다.
- 벤치마크 전체 102개(기존 82 + 신규 20), Python·JS·Bash 구문, 새 GCC guard의 `-fanalyzer -Wall -Wextra -Werror`와 ASan·UBSan·LeakSanitizer, 추적·미추적 파일의 공백 검사를 수행했다. Phase A 측정 파일 10개는 백업과 바이트가 같았다. CSV 14개와 그래프·검증 파일 18개는 별도 위치의 재생성 결과와 일치했다. Phase A 원시 파일과 백업은 읽기 전용으로 확인했다.
- #24·#46과 두 필수 선행 이슈를 수정 후 재조회해 범위를 대조했다. 두 격리 스모크 종료 후 Controller 코드 0과 workload scope 부재를 확인했다. repo 제품 코드, Phase A 측정 및 검증 절차를 수정하지 않았다. 공식 pilot과 본 측정은 활성 WSLg 좌석에서 실제 Chrome 입력 및 독립 검증을 마친 뒤 시작한다.

## Phase B Chrome 입력 검토 및 양성 대조 시도

- `tests/benchmark/phase_b_input.py`에서 검증한 시험 Chrome 창에만 활성화를 요청하고 X11 활성 창·입력 포커스를 각각 읽는다. `phase_b.py`의 준비 대기는 최대 600초로 설정할 수 있게 했으며, DOM 가시성·실제 초점·중앙의 시험 요소가 갖춰진 뒤 Agent를 시작하고 워밍업 전에 다시 확인한다. `phase_b_page.html`의 실제 DOM click에서 신뢰 여부, 정확한 대상, 왼쪽 버튼 및 해당 슬롯을 확인한다. `test_phase_b.py`에서 포커스 불일치·상실, 이벤트 대상·중복 및 준비 실패 카운트를 검증했다.
- 실제 제품 Chrome PID 12184·시작 tick 666319, 전용 프로필, X11 창 `0x800003`, ARG scope 및 renderer 4개의 메인 affinity `2,4`를 대조했다. X11 활성화 요청 뒤에도 X11 활성 창과 입력 포커스가 0이고 DOM 포커스가 false여서 수동 활성화를 요청했다. 600초 준비 마감까지 포커스를 확보하지 못했다.
- 37슬롯 양성 대조 시도는 측정창을 발행하기 전에 실패했다. 클릭·성공·신뢰 입력 0, 미발행 37, 개별 응답 실패 0, 평균·P95 미측정, 양성 대조 플래그 0이다. 실제 Chrome Web Worker 부하와 trusted click 샘플은 미검증이다. 이 결과를 공식 Phase B와 분리했다.
- 제품의 첫 Stop All은 1/2 부분 완료였다. PID 및 scope 부재와 Chrome 프로필 잔류를 별도로 확인했다. 동일 제품 Controller에서 Stop All을 재시도해 실제 Controller 종료 코드 0, 프로필 및 원래 scope 부재를 확인했다. `~/arg-benchmark-results/phase-b-chrome-positive.Nfe5CJQ0`에 실패·작업환경·두 정리 결과를 보존했다.
- `python3 -B -m unittest discover -s tests/benchmark -v`에서 105/105, Python·JS·Bash 구문, 추적·미추적 파일 공백 검사, GCC guard의 `-fanalyzer -Wall -Wextra -Werror`와 ASan·UBSan·LeakSanitizer가 통과했다. 같은 제품 SHA의 C 17/17·PTY 28/28 기록을 재사용했다. #24·#46과 #10·#14 완료를 다시 확인했다.
- Phase A CSV 14개와 보고서 산출물 18개가 별도 경로 재생성에서 일치했다. 기존 원시 파일 5,950개와 링크 48개, 산출물의 SHA-256 지문 및 두 백업을 대조했다. C/C 대칭 실험과 실제 ARG의 C/Web Worker 실험 해석을 구분했다. 기존 Agent GCC 전달·정책·No ARG·Controller 수집은 수정하지 않았고 공식 사전 실험과 본 측정은 실행하지 않았다. [수동 포커스 및 재현 명령](benchmark.md#chrome-양성-대조와-수동-창-준비)

## Phase B Chrome 입력 재검증 체크포인트

- 제품 HEAD 및 브랜치는 `1667fcc060f4b2cc597f73b61de9fe5fa3bce910`, `test/24-performance-benchmark`다. #24와 #46, 선행 #10·#14의 완료 조건을 다시 확인했다.
- 이번 수정 파일은 `phase_b_input.py`, `phase_b_page.html`, `phase_b.py`, `test_phase_b.py`, `docs/benchmark.md`, `docs/PR-pending-24.md`다. 수집기의 XTEST 포인터 이동을 제거했다. 사용자가 배치한 포인터가 X11의 확인된 Chrome 창 계층과 DOM 시험 버튼 위에 있을 때만 XTEST 누름·놓기를 보낸다. Chrome의 이벤트 벽시계를 수집기 벽시계와 직접 비교하던 방식은 두 시간 기준의 차이로 실제 신뢰된 클릭을 탈락시켰다. 슬롯 arming 및 입력/응답의 단조 시계 경과 시간으로 검증하고 DOM 핸들러 진입부터 다음 RAF까지 수집한다. 기존 37슬롯·P95 120 ms·부하·정리 기준을 유지한다.
- 활성 WSLg에서 실제 ARG의 Codex와 Chrome을 동시에 실행했다. 최종 스모크는 발행·성공·신뢰 클릭 **37/37**, 실패·누락 0, 평균 **158.31 ms**, P95 **239.60 ms**, 측정 플래그 **1**, 정리 `ok=true`였다. Chrome PID `48900`과 시작 tick `942350`, 실제 App scope, renderer `49330`과 Web Worker TID `52021`, `52022`의 affinity `2,4`를 확인했다. Web Worker 둘은 5개 전 구간에서 전진했으며 Chrome App은 43.352 CPU초를 사용했다. Codex GCC 큐 2개는 `cc1`·`as`의 cgroup과 affinity를 검증했고 창 내부 완료 22개, 실패 0개였다. 실측 제품 종료 코드 0과 Controller·원래 프로세스·workload scope·격리 프로필의 부재를 대조했다. PR #53의 유예 결함 및 이전 1/2 Stop All 후 재시도 기록은 유지했다.
- 양성 대조 합격 `control`과 두 이전 실패 `positive`, `retry`는 `~/arg-benchmark-results/phase-b-chrome-retry.F7W4x3mG`에 보존했다. `SHA256SUMS`로 원시 데이터 파일을 확인할 수 있다. 합격 시행의 `config.json`에 있는 측정 소스별 SHA-256이 현재 소스와 일치한다. 초기 포커스 실패 및 부분 Stop All의 원래 기록은 `~/arg-benchmark-results/phase-b-chrome-positive.Nfe5CJQ0`에 있다. Phase A 두 원본의 일반 파일 5,950개와 링크 48개, `~/arg24-pre-phase-b.uBTtpPdN` 및 `~/arg24-phase-a-backup.V5Sy7Y6P`의 체크섬을 대조했다. `plot_phase_a.py`에서 CSV 14개를 재집계하고 산출물 18개의 바이트 일치를 확인했다. Phase A 수집·집계·그림 코드 10개는 보관본과 바이트가 같다.
- 별도 `git archive HEAD`의 `pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c`, `make clean && make`, `./arg --help`, `make -f tests/Makefile test`를 확인했다. 빌드 경고 0, C **17/17**, PTY **28/28**이다. `python3 -B -m unittest discover -s tests/benchmark -v`는 기존 105개 및 신규 3개 모두 통과했다. 포인터와 DOM hover 일치, 검증되지 않은 네이티브 대상의 버튼 전송 방지, 다른 시간 기준과 늦거나 이른 표본을 검증했다. GCC guard `-fanalyzer -Wall -Wextra -Werror`, ASan·UBSan·LeakSanitizer와 정상·잘못된 CPU·잘못된 cgroup·인자 누락·exec 실패의 다섯 경로, 구문·공백 검사와 일반 사용자 systemd 사전 점검을 확인했다.
- 재시도 결과 디렉터리의 `validation/`에 제품 빌드·회귀, 벤치마크 회귀, GCC guard 실행, Phase A 재검증 로그를 저장했다. 결과 디렉터리에서 `sha256sum -c validation/SHA256SUMS`로 확인할 수 있다.
- 인수할 팀원에게 `git ls-files --others --exclude-standard`의 20개 작업 파일 전부를 전달한다. `tests/benchmark/`의 Phase B 소스는 `phase_b.py`, `phase_b_agent.py`, `phase_b_gcc_guard.c`, `phase_b_host.py`, `phase_b_input.py`, `phase_b_page.html`, `phase_b_work.py`, `test_phase_b.py`다. 같은 디렉터리의 기존 Phase A 파일은 `app.html`, `benchmark.py`, `chrome_probe.py`, `evidence.py`, `plot_phase_a.py`, `presets.c`, `results.py`, `spin.c`, `test_benchmark.py`, `workload.py`다. 두 문서는 `docs/benchmark.md`와 `docs/PR-pending-24.md`다. 위 두 Phase B 증거 경로, Phase A `phase-a.QrnFp2jD`, `phase-a-responsive.FTsVpwxC`, `phase-a-report.2026-12-05` 및 두 백업을 공유할 때는 기존 경로를 그대로 보존한다. 격리 브라우저 프로필과 Codex 홈은 결과 전송 대상에서 제외한다.
- 다음 순서는 #24·#46 및 전체 Phase B 변경 독립 검증, 필요 시 동일 양성 대조 재현, 사전 등록한 CPU 후보 순서 `2,4` → `2,4,6,8` → `2`의 공식 사전 실험, 선택된 환경에서 검증 승인을 기록한 양성 대조 및 공식 본 측정이다. 현재 양성 대조는 스모크이며 공식 사전·본 측정·Controller 오버헤드 본 측정은 대기 중이다. [독립 검증 명령](benchmark.md#독립-검증과-최소-시험-명령) · [사전·본 측정 명령](benchmark.md#독립-검증-후-사전본-실험-명령) · [WSLg 양성 대조 재현](benchmark.md#chrome-양성-대조와-수동-창-준비)

## 6-vCPU UTM 준비

- `phase_b.py`에 `utm-6vcpu` 프로필을 추가했다. 해당 프로필의 두 번째 후보는 VM에서 선택 가능한 `1,2,4,5`다. 허용 CPU와 SMT 관계를 확인한 뒤 수집기용 CPU를 남기고, 서로 다른 프로필의 시행을 하나의 사전 실험에 포함하지 않는다. `--codex-bin`을 지정하면 제품 실행과 No ARG 시행에서 같은 Codex 설치를 사용한다.
- macOS의 이식 관련 테스트 20개와 UTM의 벤치마크 테스트 111개·제품 PTY 테스트 28개가 통과했다. 제품 C 회귀는 Chrome Registry fixture의 단언에서 중단됐다. 제품 기준 `dev`와 #54 사이의 `src/`, `include/`, 루트 `Makefile`에는 차이가 없다. [UTM 사전 점검](benchmark.md#utm-제품-측정-사전-점검)
- UTM 실제 제품에서 Codex와 Chrome의 관리 scope, Balanced 가중치 100/100, Chrome X11 입력 준비와 Stop All 후 프로세스 및 workload scope 종료를 확인했다. Codex의 Bubblewrap이 격리 네트워크 초기화에 실패해 양성 대조 표본은 얻지 못했다. [UTM 초기 작동 확인](benchmark.md#utm-제품-빌드와-초기-작동-확인)

## UTM 핵심 정책 비교

- Ubuntu 패키지의 `bwrap-userns-restrict` 프로필을 로드해 실제 Codex App Server의 격리 명령과 GCC 실행을 확인했다. CPU `2,4`에서 ARG 미적용, Balanced, App 우선을 각 30초 측정했다. 세 조건 모두 Chrome 표본 37/37, GCC 실패 0, 종료 검증 통과였다.
- Chrome P95는 ARG 미적용 18.30 ms, Balanced 16.80 ms, App 우선 9.90 ms였다. Balanced와 App 우선에서 App CPU 비중은 50.51%와 79.73%, GCC 완료는 각각 72개와 22개였다. ARG 미적용은 GCC 70개를 완료했다.
- 환경, 재현 명령, 원시 기록 경로, 중단된 최초 ARG 미적용 시도를 문서에 기록했다. 각 조건의 유효 시행은 1회다. UTM 양성 대조, 공식 반복 측정, 독립 검증 및 전체 제품 C 회귀는 완료되지 않았다. [UTM 핵심 정책 비교 결과](benchmark.md#utm-핵심-정책-비교-결과)
