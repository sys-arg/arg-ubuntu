# PR 대기 — Issue #37 TUI·Controller 공개 계약

## 관련 Issue

- [#37 TUI·Controller 공용 읽기 상태 및 사용자 요청 인터페이스](https://github.com/sys-arg/arg-ubuntu/issues/37)
- 필수 선행 이슈 [#9](https://github.com/sys-arg/arg-ubuntu/issues/9), [#13](https://github.com/sys-arg/arg-ubuntu/issues/13), [#16](https://github.com/sys-arg/arg-ubuntu/issues/16)은 모두 Closed / Completed로 확인했다.
- [공개 선언 초안](https://github.com/sys-arg/arg-ubuntu/issues/37#issuecomment-7299129816), [B 최종 검토](https://github.com/sys-arg/arg-ubuntu/issues/37#issuecomment-7299482774), [A 최종 검토](https://github.com/sys-arg/arg-ubuntu/issues/37#issuecomment-7301723957), [C 최종 합의](https://github.com/sys-arg/arg-ubuntu/issues/37#issuecomment-7302107570)

## 구현한 기능

### 읽기 상태와 사용자 요청

- 동작 — 프로그램 설치 존재, 실행 파일, 런타임 검증을 분리한다. 요청 수락은 고유 ID로 반환하고 실제 완료는 스냅샷에 게시한다. 각 영역의 결과를 다음 수락까지 보존한다. 중복·충돌·거절은 기존 결과를 지우지 않는다. 메인 스레드 콜백의 비차단 범위, 인자 복사, 스냅샷과 문자열 차용 기간, 화면 갱신을 위한 revision을 명시했다.
- 사용 기술 — C11 enum, tagged union, const 포인터와 함수 포인터로 요청, 조회 및 소유권 경계를 표현했다.
- 핵심 코드 — [controller_view.h](../include/controller_view.h)의 `ArgProgramView`, `ArgTuiSnapshot`, `ArgControllerRequest`, `ArgTuiController`.

### 설치 승인과 재시도

- 동작 — xterm을 독립 설치 대상으로 표현하고 설치 의존성을 표시한다. `ArgInstallWorkerEvent`는 기존 이벤트에 설치 ID와 대상을 묶는다. 현재 작업과 대상이 맞는 이벤트만 처리한다. 승인 응답은 설치 ID와 승인 ID가 모두 맞을 때 한 번 소비한다. Retry는 새 ID를 발급하고 Registry 재검사 후 실패·미완료 대상과 새 승인을 처리한다. 설치 워커 완료 후 새 Registry에서 실행 준비가 확인되어야 기존 Run을 재개한다. Retry에는 이전 승인과 자동 Run 의도를 승계하지 않는다.
- 사용 기술 — C11 값 구조체, 세션 ID, 선택적 읽기 전용 고지 문자열로 단계별 계약을 선언했다. 라이선스, 시스템 패키지, VS Code 대체 경로의 승인과 호스트 인증을 별도 단계로 게시한다.
- 핵심 코드 — [controller_view.h](../include/controller_view.h)의 `ArgInstallTarget`, `ArgInstallWorkerEvent`, `ArgInstallApproval`, `ArgInstallResponse`, `ArgSetupView`.

### 정책·라이프사이클·Monitor

- 동작 — 동일한 수치의 프리셋과 명시적 Custom 선택을 구분한다. desired 저장 실패는 커널 적용을 시작하기 전에 요청 실패로 처리한다. 롤백 후 저장된 desired와 다시 읽은 applied를 구분하고 검증·롤백 오류를 slice별로 전달한다.
- 동작 — Stop 가능 여부와 실제 종료 확인을 구분한다. 실패 상태에서 소유·점유가 확인된 scope는 측정하며, 일시 미확인인 관리 후보는 Unavailable을 전달한다. All Groups는 기존 Agent/App 두 행과 같은 샘플을 사용한다. 교차 그룹 충돌은 양쪽 CPU·메모리·Share에 Unavailable을 전파한다. Stop All 부분 실패 시 화면을 유지하고, 새 요청은 최신 관리 목록에서 종료 미확인 대상을 다시 구성한다.
- 사용 기술 — `ArgInstanceId`와 상태 플래그를 값으로 전달하며 #16의 `ArgGroupMetrics`, `ArgMetricState`, `ArgScopeSnapshot`을 사용한다.
- 핵심 코드 — [arg_types.h](../include/arg_types.h)의 `ArgInstanceState`, [controller_view.h](../include/controller_view.h)의 `ArgPolicyWeightView`, `ArgInstanceView`, `ArgExitView`.

### 공통 TUI 연결 경로

- 동작 — 기존 `arg_tui_run()`의 콜백 및 Exit 동작을 유지한다. 연결용 `arg_tui_run_with_controller()`는 키와 로그가 없어도 revision이 바뀌면 다시 그린다. Stop All 완료 및 닫기 허가를 확인하기까지 화면과 이벤트를 처리한다. 터미널 인계 중 인증 쪽이 단말을 사용하며 Controller 이벤트는 계속 처리한다. 복구 모드 적용과 Controller의 IDLE 게시를 확인한 뒤 첫 프레임을 현재 크기로 그린다. 복구가 실패하면 실패 응답을 보내고 ncurses 입력·렌더를 재개하지 않는다.
- 사용 기술 — ncursesw의 `def_prog_mode()`, `endwin()`, `reset_prog_mode()`, `resizeterm()`과 Linux `TIOCGWINSZ`를 사용한다. 인계 중 `poll()`은 터미널 입력을 읽지 않으면서 대기와 연결 종료 확인을 담당한다.
- 핵심 코드 — [tui.h](../include/tui.h)의 공개 진입점, [tui.c](../src/tui.c)의 `run_tui()`, `release_terminal()`, `restore_terminal()`, `exit_ready()`.

## 주요 변경 사항

- [controller_view.h](../include/controller_view.h), [arg_types.h](../include/arg_types.h), [tui.h](../include/tui.h) — 합의된 연결 API와 워커 이벤트 전달 계약을 추가했다. 기존 `ArgCommand`와 `ArgCommandHandler`, `ArgWeightState.draft`, `ArgInstallEvent` 멤버 및 초기화 형태는 계속 사용할 수 있다. `ArgCommand`의 선언은 새 공용 헤더로 옮겼으며 `tui.h`를 통한 사용을 유지했다.
- [tui.c](../src/tui.c) — 기존 루프에 연결용 상태 조회, 터미널 인계 및 종료 확인을 추가했다. 기능별 사용자 요청과 승인 화면의 연결은 [#19](https://github.com/sys-arg/arg-ubuntu/issues/19)에서 담당한다.
- [test_controller_view.c](../tests/test_controller_view.c), [test_monitor.c](../tests/test_monitor.c), [pty_controller_driver.c](../tests/pty_controller_driver.c), [test_pty_controller.py](../tests/test_pty_controller.py) — 구조체 초기화와 실패 상태 전달, 기존 Monitor의 미확인 scope 집계, 실제 ncurses 공통 루프를 fixture로 검증했다.

## 검증 결과

- 환경 — WSL2 Ubuntu 24.04.4 LTS 일반 사용자 UID 1000, Linux 6.18.58.1, GCC 13.3.0, ncursesw 6.4.20240113. 작업 시작과 2차 대조에서 GitHub dev, 로컬 `origin/dev` 및 HEAD가 `6b01efc`로 일치했다.
- 샌드박스의 저장소 루트에서 다음 명령을 실행했다.

  ```sh
  pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
  make clean && make
  make -f tests/Makefile clean
  make -f tests/Makefile test
  make -f tests/Makefile test-pty
  ./arg --help
  git diff --check
  ```

  의존성 확인, 제품 클린 빌드, 테스트 빌드 정리, PTY 9개, 도움말 및 공백 검사가 통과했다. 전체 테스트 명령에서는 C 8개 중 #11의 `test_state_io`가 `test_paths`의 `arg_state_io_open(&io) == ARG_OK` 단언에서 중단했다. 그 앞의 C 7개는 통과했다. PTY는 별도 명령으로 실행했다. 도움말 출력은 `Usage: arg [--help]`였다.

- 샌드박스 밖의 같은 WSL2 일반 사용자 세션에서 저장소 루트의 `make -f tests/Makefile test`를 실행했다. #11을 포함한 C 실행 파일 8개와 Python PTY 테스트 9개가 모두 통과했다.
- C 계약 fixture로 요청 배열 복사, 거절 이후 결과 보존, 새 Retry·승인 ID, 늦은 이벤트, Registry 준비와 설치 완료 분리, 프리셋과 Custom 구분, desired 저장 실패 및 slice별 오류, 종료 미확인 대상의 Stop All 재구성을 확인했다. #16 실제 Monitor 코드는 임시 카운터 파일로 실패 상태 및 불확실한 scope를 검증했다.
- PTY fixture로 로그·키 없는 갱신, Stop All 대기·부분 실패 시 입력과 Resize 유지, 종료 허가 전 화면 유지, 인계 후 현재 크기 복구를 검증했다. 복구 실패를 주입해 `wgetch()`와 `wrefresh()`가 재호출되지 않는 것도 확인했다.
- 2차 검증 — 최신 #37 본문과 합의 댓글 네 건을 다시 조회했다. 각 선언과 동작을 `origin/dev` 기준 diff 및 추적하지 않는 신규 파일과 대조했다. #11 병합은 State I/O와 관련 테스트를 추가했으며 기존 TUI·Monitor 선언에 영향을 주지 않았다. 미검증 scope 경로의 전달 조건과 양쪽 Weight 실측 불일치 조건을 공개 주석에 명확히 적고 전체 회귀를 다시 통과시켰다.
- 미검증 — 실제 Registry 및 설치·호스트 권한 처리([#12](https://github.com/sys-arg/arg-ubuntu/issues/12), [#15](https://github.com/sys-arg/arg-ubuntu/issues/15), [#18](https://github.com/sys-arg/arg-ubuntu/issues/18)), 커널 CPUWeight 적용([#14](https://github.com/sys-arg/arg-ubuntu/issues/14)), 프로그램 실행·systemd·cgroup 생명주기 실측([#21](https://github.com/sys-arg/arg-ubuntu/issues/21), [#22](https://github.com/sys-arg/arg-ubuntu/issues/22))은 후속 구현에서 검증한다. 실제 제품 UI와 GUI 경로는 #19 및 #22의 연결이 필요하다. #10 동기 sd-bus 호출의 비차단 연결과 객체 소유권은 #22와 영향 모듈이 별도 협의하며, 설치 루트 조회 API는 [#39](https://github.com/sys-arg/arg-ubuntu/issues/39) 범위다.
