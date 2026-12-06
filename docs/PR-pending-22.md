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
- UI 이식 전 기준 커밋 `aab460e`의 `dev` 대비 변경은 위 네 파일과 이 기록이다.

## 데모 UI 이식

기준 커밋 `aab460e601be3359e6ed03234bce669ea80db6f6` 위에 발표용 데모의 ncursesw 화면 구성을 이식했다. [Theme](../src/theme.c)과 [Layout](../src/layout.c)이 데모 팔레트, 두 칸 여백, 가로 구분선, 하단 메뉴와 선택 행 배경을 적용한다. 너비가 줄면 메뉴 설명을 다음 줄로 내리고, 높이가 줄면 현재 선택을 포함한 메뉴 구간을 표시한다. [TUI](../src/tui.c)는 헤더에 Desired 정책과 검증 상태, 관리 프로그램 수, 비율 막대를 표시한다.

| 화면 | 렌더링과 제품 상태 |
| --- | --- |
| Main·Activity Log | 기존 메뉴 순서를 데모의 `SELECT A FEATURE` 패널에 배치한다. Activity Log는 제품의 심각도, 최신 이벤트 추적, 스크롤 위치와 셀 너비 기준 잘림을 유지한다. |
| Run·Setup | Agent/App과 프로그램 선택 목록에 Registry 준비 상태를 표시한다. 본문에 요청 접수·완료, 탐색 진단과 설치 상태를 표시한다. 실제 MVP의 자동 설치 요청은 Controller에서 `Unsupported`로 처리한다. [Run](../src/screens_run.c) · [Setup](../src/screens_setup.c) |
| Weight·Custom | 프리셋 설명과 데모의 비율 막대를 표시한다. Desired와 Applied, 진행·검증·복구 상태를 본문에 표시한다. Custom은 방향키로 편집하고 Enter로 제출하며 Esc로 취소한다. [Weight](../src/screens_weight.c) |
| Monitor | 넓으면 그룹 표, 좁으면 그룹별 본문으로 표시한다. Running과 Monitored, CPU Usage, Active Memory, Observed CPU Share와 Applied CPUWeight를 기존 Controller View에서 읽는다. [Monitor 화면](../src/screens_monitor.c) |
| Stop·Exit | 선택 목록에 표시 순번을 붙이고 상세 화면과 종료 요청은 실제 인스턴스 ID를 사용한다. 종료 확인의 기본 선택은 Cancel이다. Exit는 Stop All 진행, 일부 실패와 정리 대기를 표시한다. MVP의 Keep Programs 요청은 `Unsupported`로 처리한다. [Stop](../src/screens_stop.c) · [Exit](../src/screens_exit.c) |
| Help | 데모의 주제 목록과 상세 화면을 이식하고 MVP의 실행 범위와 키 동작을 설명한다. 제품 헤더에는 `ARG` 이름을 사용한다. [Help](../src/help.c) |

UI 이식 커밋의 변경 범위는 Theme, Layout, Menu, TUI, 기능별 화면, 회귀 테스트와 이 기록이다. 기준 커밋 대비 Controller·Controller View와 실행·정책·측정·생명주기 백엔드의 diff는 비어 있다.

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

### UI 이식 검증

- Ubuntu 24.04.4 LTS의 WSL2 일반 사용자 환경에서 기본 클린 빌드, C11 `-Wall -Wextra -Werror` 클린 빌드 및 `./arg --help`를 통과했다. 변경 UI 소스는 GCC `-fanalyzer`를 통과했다.
- C 회귀 17/17개와 Python PTY 회귀 26/26개를 통과했다. Registry State I/O 초기화가 샌드박스에서 실패해 C 회귀를 승인된 일반 사용자 권한으로 다시 실행했다. 화면 PTY 16개를 격리 소스 사본의 ASan·UBSan 빌드에서도 통과했다.
- 데모 바이너리의 `--ui-test`와 제품 화면 테스트를 별도 PTY에서 실행했다. 104×34와 48×15에서 팔레트, 정렬과 Main·Run·Weight·Custom·Monitor·Stop·Exit·Help·Activity Log를 대조했다. Stop 확인은 데모 소스와 제품 PTY로 비교했다. 데모는 임시 XDG 상태 경로에서 시작했으며 확인 화면에 진입할 관리 인스턴스가 없었다.
- PTY 기대값은 화면 제목, 위치, 선택 문자와 ANSI 색상에 맞췄다. 요청 ID·진행·실패·완료 검사에 더해 Full/Compact 전환 시 메뉴 위치와 선택 보존을 확인했다. `git diff --check`를 통과했다.

## 최종 독립 리뷰 대응

리뷰 기준은 `aab460e601be3359e6ed03234bce669ea80db6f6`이며 수정은 UI 이식 커밋 `32636e5b589d7fc3faae99d79356ead52cde9e55` 위에 적용했다. 아래 집중 회귀는 수정 전 네 건 모두 실패했고 수정 후 모두 통과했다.

| 항목 | 수정과 검증 |
| --- | --- |
| P2-1 Exit 검증 실패 | 소유권 검증 실패를 Exit 요청 결과로 게시하고 Controller 이벤트 루프를 계속 실행한다. 정책 Pending 상태와 빈 세션에서 실패를 주입해 TUI 유지, 오류 표시, Resize, Help 이동 및 소유권 조건 복구 후 Exit 성공을 확인했다. [Controller의 `pump()`](../src/controller.c) |
| P2-2 Stop All 진단 | 완료된 배치의 대상과 현재 배치에서 발생한 Stop 오류를 Lifecycle 내부 조회로 읽는다. 대상별 결과·실행 ID·errno를 Exit와 Activity Log에 게시한다. Chrome 정리 성공, Codex Running과 `ETIMEDOUT` 공존, 늦은 종료 뒤 실패 기록 보존, 이전 배치 진단 배제와 재시도를 확인했다. Exit에서 현재 인스턴스 상태는 요청 이유 아래에 따로 표시한다. [`collect_exit_report()`](../src/controller.c) · [`arg_lifecycle_stop_all_target()`](../src/lifecycle_manager_internal.h) · [Exit 화면](../src/screens_exit.c) |
| P2-3 Monitor 회복 | 미복구 스냅샷 오류가 있는 동안 기존 주기로 Lifecycle을 다시 조회한다. 마지막 인스턴스 정리 때 조회가 한 번 또는 세 번 실패하도록 주입했다. 실패 중 Unavailable, 복구 뒤 CPU Usage·Memory 0과 CPU Share Idle, 이후 추가 Lifecycle poll 중단을 확인했다. [Controller의 `pump()`](../src/controller.c) |
| P3-1 선택 Stop 거절 | 해당 호출에서 생성된 Stop 결과를 사용한다. StopUnit의 `EACCES`와 백엔드 메시지를 게시하고, 새 시도 전 조회가 실패하면 이전 오류 대신 일반 실패 메시지를 표시한다. [`request_stop()`](../src/controller.c) · [`arg_lifecycle_stop_with_result()`](../src/lifecycle_manager_internal.h) |

Ubuntu 24.04.4 LTS·WSL2의 일반 사용자 환경에서 다음 검증을 수행했다.

- 기본·C11 `-Wall -Wextra -Werror` 클린 빌드 및 `./arg --help` 통과.
- 전체 C 17/17개, Python PTY 27/27개 통과. Controller 집중 회귀, Lifecycle Manager·프로세스 어댑터와 UI 이식 회귀를 포함한다.
- Controller·Lifecycle·UI 소스 및 Controller 테스트의 GCC `-fanalyzer -Werror` 통과.
- 격리 사본의 Controller·Lifecycle C 실행 파일 3개와 Controller·화면 PTY 21개에서 ASan·UBSan·LeakSanitizer 통과. 전체 회귀와 누수 검사는 승인된 일반 사용자 권한으로 실행했다.
- #22와 #23 최신 본문 및 기준 브랜치 diff를 다시 대조했다. UI 변경은 Exit의 진단 본문에 한정되며 Theme·Layout·Menu·Monitor 화면, Controller View와 Lifecycle 공개 헤더의 diff는 비어 있다.

## Chrome 시작 페이지와 Custom Weight

- Chrome은 독립 프로필에서 `https://www.google.com/`을 연다. 실행 argv와 Chrome이 단일 문자열로 바꾼 명령행의 메인 PID 식별에 같은 URL을 사용한다. 런처 회귀는 URL, 프로필과 실행 플래그를 확인한다. GUI 인수 도구는 페이지 제목에 의존하지 않고 검증 전용 Chrome PID의 표시 중인 창이 하나일 때 그 창을 사용한다. [Process Manager](../src/process_manager.c) · [런처 회귀](../tests/test_program_launch.c) · [GUI 인수 도구](../tests/integration/close_lifecycle_window.py)
- Custom Weight의 상단 보라색 게이지와 퍼센트는 편집 중인 비율을 표시한다. Left/Right로 비율을 조정하고 Up/Down으로 Apply 또는 Cancel을 선택한다. Enter는 선택을 실행하고 Esc는 변경을 취소한다. Apply가 기본 선택이며 Resize 후에도 편집 값과 선택이 유지된다. Desired와 Applied는 기존 Controller View를 읽는다. [Custom Weight](../src/screens_weight.c) · [헤더](../src/tui.c) · [PTY 회귀](../tests/test_pty_screens.py)
- Chrome 런처와 Lifecycle 결합 테스트, 기본·C11 `-Werror` 클린 빌드, `./arg --help`, 변경 C 소스의 GCC `-fanalyzer`, 화면 PTY 17개의 ASan·UBSan 검증을 통과했다. GUI 인수 도구는 빌드와 Python 구문 검사를 통과했다. 실제 Chrome 페이지 로드와 창 닫기는 GUI 인수에서 확인한다.
- 전체 재실행에서 C 17/17개와 Python PTY 28/28개를 통과했다. 첫 전체 회귀의 Lifecycle 프로필 정리 타임아웃은 원인을 확정하지 못했다. 같은 테스트는 단독 및 전체 재실행에서 모두 통과했다.

## 알려진 백엔드 결함

| 잔여 결함 | 인수에 미치는 영향 |
| --- | --- |
| 원래 Unit이 inactive 또는 MISSING인 일부 Stop 만료에서 Lifecycle의 현재 Stopping이 남는다. | 해당 경로에서는 요청 실패와 인스턴스 상태가 다를 수 있다. 현재 Stopping이 게시되면 Monitor에서 제외될 수 있으므로 #23에서 살아 있는 PID와 scope 상태를 함께 기록한다. |
| 새로운 Stop All에 이전 선택 Stop 실패가 잘못 집계될 수 있다. | 현재 종료·정리가 완료돼도 그 배치가 실패를 보고할 수 있다. Controller는 배치 실패를 그대로 전달하고 TUI와 잠금을 유지한다. |

두 건은 [PR #53 재리뷰](https://github.com/sys-arg/arg-ubuntu/pull/53#pullrequestreview-6211337433)의 미해결 항목이다. 위 영향은 코드와 리뷰 결과에 근거하며 최종 후보에서 실제 호스트 재현은 미검증이다.

## 남은 실제 인수

[#23 절차](acceptance-tests.md)에 따라 검증 전용 Ubuntu 일반 사용자 GUI·WSLg 세션에서 제품을 실행한다. Codex의 독립 xterm과 Chrome 창, 테스트 프로필, 실제 PID/start time·systemd `ControlGroup`·`/proc/<PID>/cgroup`·`cgroup.procs`를 확인한다. 실행 중 정책별 `cpu.weight`, Monitor의 `cpu.stat` 변화량 및 `memory.current`를 TUI와 대조한다. 자연 종료, 선택 Stop, Stop All 및 Exit의 실제 회수·Unit·점유·프로필·잠금 상태와 보호 대상 프로그램·파일을 확인한다. 이번 단계에서는 실제 제품 TUI·GUI·라이브 systemd/cgroup 인수 및 #24 제품 성능 측정을 수행하지 않았다.
