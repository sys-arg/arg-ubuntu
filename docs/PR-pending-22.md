# Controller MVP 최종 통합 변경 기록

## 관련 Issue

- 제품 통합과 Controller–TUI 공개 계약. [Issue #22](https://github.com/sys-arg/arg-ubuntu/issues/22) · [워커 및 최소 연동 제안](https://github.com/sys-arg/arg-ubuntu/issues/22#issuecomment-7436134500) · [Issue #37](https://github.com/sys-arg/arg-ubuntu/issues/37)
- 발표용 MVP 범위와 검증 수준. [Issue #45](https://github.com/sys-arg/arg-ubuntu/issues/45#issuecomment-7350317531) · [Issue #46](https://github.com/sys-arg/arg-ubuntu/issues/46)
- 실제 Ubuntu·WSLg 제품 인수 절차. [Issue #23](https://github.com/sys-arg/arg-ubuntu/issues/23) · [인수 테스트 문서](acceptance-tests.md)

Issue #22의 필수 선행 #10·#11·#14·#16·#19·#37은 GitHub에서 Closed·Completed를 확인했다. 검증 뒤 다시 조회한 #22 본문은 착수 시점과 동일했다.

## 통합 기준

GitHub `dev`, 로컬 `origin/dev`, 통합 브랜치의 시작 HEAD가 모두 `4fa1b212cd7a031fa3b17d40e32cebf0c6635f23`였다. 세 PR의 병합 대상은 `dev`이며 아래 SHA가 로컬 기준 이력과 일치했다.

| 백엔드 | 병합 커밋 |
| --- | --- |
| Process Manager [PR #50](https://github.com/sys-arg/arg-ubuntu/pull/50) | `1b44e6f5568dc44b21171a4e68e4e19c36bd9591` |
| App Scope [PR #52](https://github.com/sys-arg/arg-ubuntu/pull/52) | `56caaaf63c05fc91a06802538bfe0804c41ad4ed` |
| Lifecycle Manager [PR #53](https://github.com/sys-arg/arg-ubuntu/pull/53) | `4fa1b212cd7a031fa3b17d40e32cebf0c6635f23` |

`feature/22-mvp-final-integration`에서 Controller 변경 두 건을 순서대로 `git cherry-pick -x`로 적용했다.

| 원본 | 적용 결과 | 범위 |
| --- | --- | --- |
| `179144118c06ce3574862c49c3521cbf6e0ee146` | `27b7fe5` | 실행·Lifecycle 연동, Controller 회귀 및 PTY |
| `244cdfb7ab15ee2ef83d437632236a13d3f4fc3d` | `9537fd2` | Registry 연속 실패 복구, 스냅샷 할당 실패, 최초 실행 오류 보존 |

`tests/Makefile`은 자동 병합됐으며 Controller용 테스트 규칙과 dev의 Lifecycle 결합 테스트·검증 도구 규칙이 함께 유지됐다. 두 커밋의 코드 패치는 `git range-diff`로 대조했다. 임시 통합 브랜치 `local/22-mvp-final-candidate`는 `8ac69b15d42648e23963526fb58e04032dca71f3`에서 보존했다.

## 구현한 기능

| 기능 | 연결한 기술과 동작 |
| --- | --- |
| Run 및 Registry | `run_program()`이 새 탐색의 Ready와 세대를 확인하고 Process Manager의 `arg_process_launch()`에 전달한다. 제품 Run은 Codex CLI와 Google Chrome을 지원한다. 5초 안에 실제 PID/start time과 소속이 확인된 Running을 요청 성공으로 게시한다. Registry 연속 실패는 단일 워커에서 재탐색하고 새 Run 요청을 기다린다. |
| CPUWeight | `backend()`의 정책 작업이 `arg_resource_apply()`·`arg_resource_prepare()`를 사용하고 커널 확인 결과를 게시한다. Balanced, Weight to App, Weight to Agent, 지원되는 Custom 경로를 유지한다. |
| App Scope 및 Lifecycle | `poll_launches()`가 Process Manager의 최신 이탈 증거, 실행 시 복사한 Chrome 네이티브 파일 식별 정보와 scope 세대를 App Scope에 전달한다. 이동이 시도됐거나 소속이 확인되면 Process Manager를 다시 poll한다. `read_launch()`는 최신 어댑터로 `ArgProcessInfo`의 `invocation_exited`와 `payload_not_started`를 전달한다. Lifecycle의 `termination_confirmed`는 실제 메인 종료 증거, 직접 자식 회수와 원래 scope·Unit 확인을 포함한다. 직접 자식 회수는 Process Manager가 맡는다. |
| Monitor | `snapshot_processes()`에서 Lifecycle이 빌려준 관리 scope 값과 경로를 워커 완료 데이터에 복사한다. `sample_monitor()`가 cgroup v2 CPU·메모리 카운터를 읽는다. Lifecycle 스냅샷이 없을 때 표시 가능한 인스턴스와 확인된 PID 수는 유지하고 측정값은 Unavailable로 표시한다. Controller의 행 할당이 실패하면 이전 ID와 Stop 선택 정보가 유지된다. |
| 선택 Stop | `request_stop()`이 Lifecycle이 수락한 대상 ID를 Controller 요청 ID에 묶는다. `finish_stop()`은 `ArgLifecycleInfo.stop`의 최종 결과를 게시한다. StopUnit 수락은 진행 상태이며, 성공은 종료·정리가 확인된 요청에만 게시한다. 기한 이후 현재 상태가 Exited로 바뀌어도 해당 요청의 `ETIMEDOUT`은 유지된다. |
| Stop All 및 Exit | `request_exit()`은 수락한 배치의 결과만 현재 Controller 요청에 연결한다. `finish_exit()`은 배치의 결과·완료 수와 각 인스턴스의 실제 종료·정리를 확인한다. `verify_exit()`이 ARG 계층의 소유·점유를 확인하고 Lifecycle과 Process Manager 해제를 끝내면 TUI가 닫힌다. 잠금은 워커가 정리를 마치고 Controller가 해제될 때까지 유지한다. |
| Activity Log 및 TUI | `observe_process()`와 `observe_run_result()`는 Lifecycle의 최초 실행 단계·errno와 이후 PID·scope·정리 오류를 전달한다. `publish_stop_outcome()`은 실제 요청 ID와 결과를 기록한다. 기존 ncurses 메뉴, 입력·Resize와 터미널 복원 흐름을 사용한다. 자동 설치와 Keep Programs 요청은 사용 불가로 처리한다. |

실행, 종료 및 Monitor의 공개 계약은 [Process Manager 헤더](../include/process_manager.h), [Process 어댑터](../include/lifecycle_process_adapter.h), [Lifecycle 헤더](../include/lifecycle_manager.h), [Monitor 헤더](../include/monitor.h), [생명주기 연동 문서](lifecycle-management.md)를 따른다.

## 주요 변경 사항

- [src/controller.c](../src/controller.c)의 워커와 요청 게시에서 최신 Lifecycle 상태·오류·스냅샷 계약을 반영했다.
- [tests/test_controller.c](../tests/test_controller.c)에서 정상 Scope·Running 복구와 이전 Stop 실패, 만료 시점의 실제 종료, 실패한 새 Stop All과 이전 배치, 수락 뒤 스냅샷 실패 및 가장 이른 실행 종료 경로를 검증한다.
- [tests/test_pty_controller.py](../tests/test_pty_controller.py)와 [tests/Makefile](../tests/Makefile)에 재사용한 Controller–ncurses PTY 회귀 및 빌드 대상이 포함된다.
- `dev` 대비 변경은 위 네 파일과 이 기록이다. 제품 진입점, 공용 헤더, 루트 Makefile 및 이미 병합된 백엔드 코드에는 diff가 없다.

## 검증 결과

Ubuntu 24.04.4 LTS, WSL2 x86-64, Linux `6.18.58.1-microsoft-standard-WSL2`, 일반 사용자, GCC 13.3.0, GNU Make 4.3, Python 3.12.3, libsystemd 255, cgroup v2 환경에서 실행했다.

저장소 루트에서 기본 및 엄격 빌드와 전체 회귀를 수행했다. 양쪽에서 C 테스트 실행 파일 **17/17개**, Python PTY **25/25개**, `./arg --help`가 통과했다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean && make
./arg --help
make -f tests/Makefile clean
make -f tests/Makefile test
make clean && make CFLAGS='-std=c11 -Wall -Wextra -Werror'
./arg --help
make -f tests/Makefile clean
make -f tests/Makefile test CFLAGS='-std=c11 -Wall -Wextra -Werror'
make -f tests/Makefile tests/.build/verify_program_launch tests/.build/verify_app_scope \
  tests/.build/verify_lifecycle CFLAGS='-std=c11 -Wall -Wextra -Werror'
```

- Controller 집중 회귀는 `tests/.build/test_controller`의 `registry-recovery`, `snapshot-allocation`, `launch-error`, `lifecycle` 인자로 확인했다. Registry 세대 재확인·연속 실패 후 자동 복구, 실패 Run 결과 보존·자동 재실행 방지, 다중 인스턴스, Run 수락과 Running 구분, 스냅샷 할당 실패 이후 ID 보존을 검증했다. Controller–ncurses PTY에서는 단일 워커가 대기 중일 때 입력·Resize와 정상 Exit 후 터미널 복원을 확인했다.
- 전체 C 회귀에서 Registry·CPUWeight·Monitor와 `test_lifecycle_manager`, `test_lifecycle_process`, `test_program_launch`, `test_app_scope`를 실행했다. Process/Lifecycle 결합 테스트는 Linux의 실제 자식·pidfd와 테스트용 Unit·cgroup 백엔드를 사용한다.
- 실제 검증용 실행 파일 `verify_program_launch`, `verify_app_scope`, `verify_lifecycle` 및 `tests/integration/probe_user_bus.c`를 빌드했다. `check_environment.sh`와 `collect_evidence.sh`는 `bash -n`을 통과했다.
- `src/controller.c`와 `tests/test_controller.c`는 `gcc -fanalyzer -Werror`를 통과했다. 전체 변경 경로와 diff를 #22 본문에 대조하고 `git diff --check`를 실행했다.
- 격리된 소스 사본에서 `test_controller`, `test_lifecycle_manager`, `test_lifecycle_process`의 ASan·UBSan·LeakSanitizer가 통과했다. 빌드에는 `-fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie`, 링크에는 `-fsanitize=address,undefined -no-pie`를 사용하고 `ASAN_OPTIONS=detect_leaks=1:halt_on_error=1` 및 `UBSAN_OPTIONS=halt_on_error=1`로 실행했다.
- 샌드박스에서 Registry의 State I/O 초기화와 LeakSanitizer의 스레드 검사가 실패했다. 전체 회귀와 누수 검사는 샌드박스 밖 일반 사용자 권한으로 다시 실행해 통과했다.

## 알려진 백엔드 결함

| 잔여 결함 | 인수에 미치는 영향 |
| --- | --- |
| 원래 Unit이 inactive 또는 MISSING인 일부 Stop 만료에서 Lifecycle의 현재 Stopping이 남는다. | 해당 경로에서는 요청 실패와 인스턴스 상태가 다를 수 있다. 현재 Stopping이 게시되면 Monitor에서 제외될 수 있으므로 #23에서 살아 있는 PID와 scope 상태를 함께 기록한다. |
| 새로운 Stop All에 이전 선택 Stop 실패가 잘못 집계될 수 있다. | 현재 종료·정리가 완료돼도 그 배치가 실패를 보고할 수 있다. Controller는 배치 실패를 그대로 전달하고 TUI와 잠금을 유지한다. |

두 건은 [PR #53 재리뷰](https://github.com/sys-arg/arg-ubuntu/pull/53#pullrequestreview-6211337433)의 미해결 항목이다. 위 영향은 코드와 리뷰 결과에 근거하며 최종 후보에서 실제 호스트 재현은 미검증이다.

## 남은 실제 인수

[#23 절차](acceptance-tests.md)에 따라 검증 전용 Ubuntu 일반 사용자 GUI·WSLg 세션에서 제품을 실행한다. Codex의 독립 xterm과 Chrome 창, 테스트 프로필, 실제 PID/start time·systemd `ControlGroup`·`/proc/<PID>/cgroup`·`cgroup.procs`를 확인한다. 실행 중 정책별 `cpu.weight`, Monitor의 `cpu.stat` 변화량 및 `memory.current`를 TUI와 대조한다. 자연 종료, 선택 Stop, Stop All 및 Exit의 실제 회수·Unit·점유·프로필·잠금 상태와 보호 대상 프로그램·파일을 확인한다. 이번 단계에서는 실제 제품 TUI·GUI·라이브 systemd/cgroup 인수 및 #24 제품 성능 측정을 수행하지 않았다.
