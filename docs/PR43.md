# PR 번호 미정 · 기능별 TUI 화면 구현

## 관련 Issue

- [Issue #19 · 기능별 화면 구현](https://github.com/sys-arg/arg-ubuntu/issues/19)
- [선행 Issue #13 · 공통 TUI](https://github.com/sys-arg/arg-ubuntu/issues/13)
- [선행 Issue #37 · 공용 읽기 상태와 요청 계약](https://github.com/sys-arg/arg-ubuntu/issues/37), [병합된 PR #41](https://github.com/sys-arg/arg-ubuntu/pull/41)
- [#12 Registry 합의](https://github.com/sys-arg/arg-ubuntu/issues/12#issuecomment-7304623334), [#14 Weight](https://github.com/sys-arg/arg-ubuntu/issues/14), [#16 Monitor](https://github.com/sys-arg/arg-ubuntu/issues/16), [#21 생명주기](https://github.com/sys-arg/arg-ubuntu/issues/21), [#22 제품 통합](https://github.com/sys-arg/arg-ubuntu/issues/22)

## 구현한 기능

### Run과 Initial Setup

- 동작 — 메인 메뉴에서 Run → Agent/App → 프로그램으로 이동한다. Registry 뷰의 설치 여부, 준비 상태 및 실패 원인을 보여 준다. 미설치 프로그램은 확인 후 공식 설치 요청을 보내고, Ready 확인과 Run 재개를 Controller에 맡긴다.
- 동작 — Setup은 Install All, Select Programs, Install One, Continue를 제공한다. 프로그램·xterm 설치 대상, 의존 프로그램, 설치 진행률·실패·부분 완료와 Retry를 표시한다. 라이선스, 시스템 패키지, VS Code tar.gz 대체 설치의 고지를 구분하고 현재 설치 ID와 승인 ID로 승인 또는 거절을 전달한다. Retry는 현재 실패·부분 완료 ID를 참조하고 자동 Run 의도와 승인 처리는 새 작업의 Controller 계약을 따른다.
- 사용 기술 — C11의 값 타입과 안정적인 카탈로그 키로 화면의 선택을 보관한다. 메인 스레드에서 `ArgSetupView`와 `ArgProgramView`를 읽고 Controller 콜백으로 요청을 제출한다. 시스템 패키지 인증은 #37의 터미널 인계·복구 경로를 사용한다.
- 핵심 코드 — [screens_run.c](../src/screens_run.c)의 `screens_run_action()`, [screens_setup.c](../src/screens_setup.c)의 `screens_setup_sync()`, `screens_setup_action()`.

### Weight와 Monitor

- 동작 — App 우선, Agent 우선, Balanced 및 Custom을 표시한다. Custom의 방향키는 1~99%의 Agent draft를 바꾸고 Enter는 적용을 요청하며 Esc는 편집을 취소한다. desired, applied, 값의 확인 여부와 정책 모듈의 검증·적용·롤백 진단을 표시한다. 양쪽 실측값이 알려진 Pending과 롤백 불가 사유도 표시한다.
- 동작 — All Groups에 같은 스냅샷의 Agent/App 두 행을 표시하고 그룹별 화면에서 각 행을 조회한다. 화면 폭이 부족하면 그룹별 지표를 여러 줄로 배치한다. running / monitored, CPU Usage, Observed CPU Share, Memory MiB와 Warm-up·Idle·Unavailable 상태를 보여 준다.
- 사용 기술 — C11의 `ArgWeightSelection`으로 선택 모드와 draft를 요청하고 정책 검증 상태를 그대로 표시한다. #16의 `ArgGroupMetrics`를 읽으며 같은 구간의 Agent/App 값을 각각 표시한다.
- 핵심 코드 — [screens_weight.c](../src/screens_weight.c)의 `screens_weight_view()`, `screens_weight_action()`, [screens_monitor.c](../src/screens_monitor.c)의 `screens_monitor_view()`.

### Stop, Help와 Exit

- 동작 — Stop은 인스턴스의 안정적인 ID를 선택에 보관한다. 확인 기본값은 Cancel이다. 목록 순서와 화면 크기가 바뀌어도 같은 ID를 유지한다. 대상이 사라지거나 종료가 확인되면 확인을 닫고 목록에 돌아간다. Enter 직전에 최신 스냅샷에서 같은 ID와 Stop 가능 상태를 확인하며, 수락 이후에는 상태와 결과를 표시한다.
- 동작 — Help에서 기능, 설치 및 키 조작 설명을 항목별로 열어 읽을 수 있다. Exit은 Keep Programs, Stop All and Exit, Cancel을 제공한다. 부분 실패 시 화면과 이벤트 처리를 유지하고 실패 원인과 재시도 선택지를 표시한다. Stop All은 실제 전체 종료와 `may_close_tui`를 함께 확인한다.
- 사용 기술 — `ArgInstanceId`, `ArgRequestStatus`, `ArgExitMode`의 값 비교와 Controller의 상태 게시 계약을 사용한다. Help는 정적인 화면 텍스트와 공통 키 탐색을 사용한다.
- 핵심 코드 — [screens_stop.c](../src/screens_stop.c)의 `screens_stop_sync()`, `screens_stop_action()`, [help.c](../src/help.c)의 `screens_help_action()`, [screens_exit.c](../src/screens_exit.c)의 `screens_exit_view()`, [tui.c](../src/tui.c)의 `exit_ready()`.

### 공통 레이아웃과 이벤트 처리

- 동작 — 메인 메뉴 여섯 개, 상단 상태, Activity Log를 기존 레이아웃과 테마로 표시한다. Resize 후 경로·선택·읽기 위치·편집·확인과 설치 상태를 유지한다. 새 입력이나 로그 없이도 Controller revision이 바뀌면 다시 그린다.
- 사용 기술 — ncursesw 렌더링을 메인 스레드에서 수행한다. 키를 받은 뒤 Controller를 다시 pump하여 최신 스냅샷으로 처리하고, 변경 콜백 이후 새 주기의 스냅샷을 조회한다. 화면에는 값 타입과 정적 카탈로그 키만 보관한다. 스크롤은 텍스트와 줄 안의 위치를 기준으로 폭 변경 후 다시 배치한다.
- 핵심 코드 — [screens.c](../src/screens.c)의 `screens_sync()`, `screens_view()`, `screens_key()`, [tui.c](../src/tui.c)의 `draw_feature()`, `run_tui()`.

## 주요 변경 사항

- [screens.h](../src/screens.h), [screens_internal.h](../src/screens_internal.h), [screens.c](../src/screens.c)에 TUI 내부 화면 전환, 선택·스크롤 상태와 공통 표시를 둔다. 기능별 동작은 `src/screens_*.c`와 [help.c](../src/help.c)에 둔다.
- [tui.c](../src/tui.c)에 Controller 진입점의 화면 렌더링과 최신 스냅샷 기반 키 처리를 연결한다. 레거시 `arg_tui_run()` 호출과 #37 터미널 인계·복구 경로를 유지한다. 공개 헤더, 제품 진입점과 두 Makefile의 변경은 0건이다.
- [test_menu.c](../tests/test_menu.c)는 상태 전환과 요청 인자, [pty_screens_driver.c](../tests/pty_screens_driver.c)와 [test_pty_screens.py](../tests/test_pty_screens.py)는 ncurses 화면, 키, Controller 상태 변화와 요청 기록을 검증한다.
- [pty_tui_build.py](../tests/pty_tui_build.py)는 PTY fixture의 TUI 링크 목록을 공유한다. 기존 [test_pty_layout.py](../tests/test_pty_layout.py)와 [test_pty_controller.py](../tests/test_pty_controller.py)에 이 목록을 연결하고, #37 테스트가 실제 Exit 메뉴를 기다리도록 갱신했다.

### 독립 최종 리뷰의 P2 수정

- Setup — 같은 설치 ID에서 `Review Approval` 행이 `Retry`로 바뀔 때 이전 Enter가 재시도를 제출할 수 있었다. 행의 동작 종류, 설치 ID와 승인 ID를 함께 비교하고, 선택이 무효화되면 `Back`을 기본으로 표시한다. 기존 확인 키와 ncurses 버퍼 입력은 새 화면을 그리기 전에 폐기한다. 새 화면에서 Retry를 선택하고 Enter를 눌러야 재시도를 제출한다. [screens_setup.c](../src/screens_setup.c)의 `progress_action_at()`과 `screens_setup_sync()`, [tui.c](../src/tui.c)의 `run_tui()`.
- 화면 밖 선택 — 스크롤로 `Approve`가 화면 밖에 있을 때도 Enter가 승인할 수 있었다. 현재 뷰포트에 선택 행이 있는지 검사하고, 화면 밖이면 첫 Enter로 선택 행을 다시 표시한다. 표시 후 다음 Enter가 요청을 제출한다. [screens.c](../src/screens.c)의 `screens_key()`.
- Exit — Stop All 수락 후에도 `Cancel`이 표시돼 진행 중인 요청을 취소한 것처럼 보였다. 대기 화면은 `Return to Main (Stop All continues)`와 진행 안내를 표시한다. Main에서도 진행 상태를 볼 수 있다. 부분 실패 뒤에는 기존 재시도 선택을 복원하고, Stop All은 전체 종료 확인과 `may_close_tui`가 충족되면 닫힌다. [screens_exit.c](../src/screens_exit.c)의 `screens_exit_sync()`와 `screens_exit_view()`, [tui.c](../src/tui.c)의 `exit_ready()`.

## 검증 결과

- WSL2 Ubuntu 24.04.4 LTS 일반 사용자(UID 1000), 커널 `6.18.58.1-microsoft-standard-WSL2`, GCC 13.3.0, Python 3.12.3, ncursesw 6.4.20240113, `xterm-256color` PTY, `C.UTF-8`에서 검증했다. 기준 `origin/dev`와 HEAD는 `bf878c7b2941eb22cfd7b17ecc39968ff70b561b`다.
- 다음 명령을 저장소 루트에서 재실행했다. 의존성 검사, 클린 빌드, 테스트 정리, 도움말 및 공백 검사가 통과했다. `./arg --help`는 `Usage: arg [--help]`를 출력했다. 샌드박스의 전체 테스트는 기존 #11 `test_state_io` 경로 검사에서 중단됐다. 샌드박스 밖 WSL2 일반 사용자 환경에서 재실행한 전체 회귀는 C 실행 파일 9개와 Python PTY 사례 21개가 통과했다. 이번 수정은 `test_menu`에 C 사례 2개와 화면 PTY 사례 3개를 추가했다.

  ```bash
  pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
  make clean && make
  make -f tests/Makefile clean
  make -f tests/Makefile test
  ./arg --help
  git diff --check
  git diff --check origin/dev
  ```

| 범위 | 검증 결과 |
| --- | --- |
| Run / Setup | 그룹 우선 탐색, Back/Esc와 이전 선택, 설치 여부와 Ready, 설치 후 Controller 재개, 일괄·선택·개별 설치, Continue, xterm과 부분 실패를 확인했다. 새 Retry ID와 승인 ID, 중복·오래된 응답 차단은 요청 기록 및 C 상태 검증으로 확인했다. |
| Weight | 세 프리셋, Custom 1%·99% 경계, 취소와 적용, Resize 이후 draft, 양쪽 실측값이 알려진 Pending, 롤백 불가 사유를 확인했다. |
| Monitor | All Groups 두 행, Agent/App 화면 이동, Warm-up·Idle·Unavailable과 입력·로그 없는 revision 갱신을 확인했다. fixture의 Agent 행에서 0 running / 2 monitored와 CPU 125.5%를 함께 표시했다. |
| Stop | 기본 Cancel, 재정렬 및 10×3 Resize, 확인 중 Stop 불가 전환, 종료 확인 후 목록 복귀, 중복 요청 차단을 확인했다. Enter 입력 직후 대상이 사라지는 스냅샷을 주입했을 때 잘못된 Stop 요청은 0건이었다. |
| Help / Exit / 공통 | 여섯 메뉴, Help 탐색과 폭 변경 후 읽기 위치, Exit Cancel과 두 종료 모드, Stop All 부분 실패·재시도·완료 조건, 10×3까지 반복 Resize 및 정상 종료 후 터미널 속성 복구를 확인했다. #13, #16, #37 회귀도 통과했다. |
| 리뷰 회귀 | PTY에서 같은 설치 ID의 Partial 전환 직전에 Enter와 추가 방향키·Enter를 입력했다. 키 대기열이 비울 때까지 Retry 요청 0건이었고 새 선택과 Enter로 1건을 제출했다. 40×6에서 화면 밖 Approve는 첫 Enter로 복원됐고 승인 요청은 둘째 Enter에서만 1건 기록됐다. Stop All 대기 중 Cancel이 표시되지 않았고 Main 복귀 뒤에도 요청 1건이 계속 진행됐다. 전체 종료 확인과 터미널 닫기 허용을 각각 지연한 두 경로, 부분 실패 후 재시도를 확인했다. |

- GitHub에서 #19의 최신 본문과 #13·#37 완료 상태를 다시 조회하고 `origin/dev` 기준 변경과 대조했다. #37의 Controller 계약과 종료 조건을 유지한다. 신규 파일 공백 검사와 변경량 확인에는 `git diff --no-index`를 사용했다.
- 실제 Registry·설치 Worker, sudo 인증, 커널 CPUWeight, systemd 및 GUI 프로그램의 실행·종료, 제품 무인자 경로의 화면 연결은 #22 및 담당 백엔드 이슈의 통합 검증 범위다. 이번 화면 검증은 Controller fixture와 실제 PTY에서 수행했다.
