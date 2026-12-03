# PR 예정 · Controller 발표용 MVP 1차 통합

## 관련 Issue

- [#22 Controller 이벤트 루프와 UI·백엔드 통합](https://github.com/sys-arg/arg-ubuntu/issues/22)의 1차 구현이다.
- [#45 검증 범위 합의](https://github.com/sys-arg/arg-ubuntu/issues/45)와 [#46 발표용 MVP 개발 방향](https://github.com/sys-arg/arg-ubuntu/issues/46)을 확인했다. [#47 공통 개발 규칙 PR](https://github.com/sys-arg/arg-ubuntu/pull/47)은 확인 시점에 열려 있었다.
- 필수 선행 이슈 [#10](https://github.com/sys-arg/arg-ubuntu/issues/10), [#11](https://github.com/sys-arg/arg-ubuntu/issues/11), [#14](https://github.com/sys-arg/arg-ubuntu/issues/14), [#16](https://github.com/sys-arg/arg-ubuntu/issues/16), [#19](https://github.com/sys-arg/arg-ubuntu/issues/19), [#37](https://github.com/sys-arg/arg-ubuntu/issues/37)은 모두 완료로 닫혀 있다.

## 구현한 기능

### 제품 초기화와 Controller–TUI 연동

- 동작 — 일반 사용자 터미널에서 State I/O와 사용자별 Controller 잠금을 초기화하고 Main 화면으로 진입한다. 잠금 충돌, 상태 초기화 실패 또는 Cgroup Manager 연결 실패 시 이유를 표시하고 종료한다.
- 사용 기술 — POSIX `isatty()`, `getuid()`, `geteuid()`, 기존 `arg_state_lock()`과 `arg_tui_run_with_controller()`를 사용한다. 요청을 수락할 때만 ID를 할당하고, 메인 스레드가 읽기 전용 스냅샷과 Activity Log를 게시한다.
- 핵심 코드 — `src/main.c`의 `run()`과 `src/controller.c`의 `arg_controller_create()`, `submit()`, `pump()`, `arg_controller_destroy()`.

### 실제 CPUWeight 정책

- 동작 — Balanced, Weight to App, Weight to Agent, Custom 및 기존 숫자 가중치 요청을 연결한다. 저장된 모드로 초기화하고, 정책 모듈이 재관측한 값과 Pending·Applied·Mismatch 및 그룹별 적용·조회·롤백 정보를 공개한다. 쓰기가 미확정이거나 적용 여부를 구분할 수 없으면 기존 요청 ID로 재확인하고 새 정책과 종료 요청을 Busy로 거절한다. 준비·조회 실패를 확인한 사용자 정책 요청은 실패를 게시하며, 커널 검증은 Pending으로 유지한다.
- 사용 기술 — 단일 POSIX 스레드가 #10 Cgroup Manager와 #14 Resource Controller의 동기 D-Bus 호출, 커널 파일 읽기, Policy Manager의 저장·복원 호출을 직렬로 실행한다. 메인 스레드와 워커는 요청과 완료 복사본만 교환한다. 메인 스레드가 `arg_resource_log_result()`를 호출한다.
- 핵심 코드 — `src/controller.c`의 `backend()`, `policy_selection()`, `publish_policy()`, `slice_view()`.

### Monitor와 미연결 백엔드

- 동작 — 첫 샘플 전에는 지표를 Unavailable로 표시한다. 현재 관리 scope가 없어 샘플 이후에는 두 그룹의 실행·측정 수가 0, CPU와 메모리가 0, CPU Share가 Idle이다. 샘플 자체가 실패하면 Unavailable과 로그를 게시한다. Codex CLI, Claude Code, Chrome, VS Code를 기존 그룹에서 Unknown으로 표시한다. Run·설치·Retry·선택 Stop과 Keep Programs는 거절한다.
- 사용 기술 — 메인 스레드에서 실제 관리 목록을 `ArgScopeSnapshot`으로 전달하고 `arg_monitor_create()`, `arg_monitor_sample()`, `arg_monitor_get()`을 사용한다. #16 Monitor가 1초 샘플 주기를 적용한다. Setup은 Inactive로 시작한다.
- 핵심 코드 — `src/controller.c`의 `programs`, `sample_monitor()`, `submit()`.

### Stop All 및 정리

- 동작 — 현재 실행 관리 목록이 비어 있고 `arg.slice`의 소유권과 하위 계층의 무점유를 확인한 경우에만 Stop All을 완료한다. 정책 준비·조회 실패로 Pending인 동안에도 쓰기 미확정 징후가 없고 워커가 비어 있으면 읽기 전용 Stop All 검사를 수락한다. 이때 확인이 실패하면 Stop All을 실패로 게시하고 기존 TUI 오류 경로로 터미널을 복구한 뒤 사유와 종료 코드 1을 반환한다. 정책이 Pending이 아닌 경우에는 Stop All 실패 사유를 표시하고 TUI를 유지한다. 이전 실행에서 남은 Unit은 보존한다. TUI 반환 후 워커를 합류시키고 State I/O와 잠금을 정리한다.
- 사용 기술 — #10은 호출자 제공 owner를 사용한다. 이번 구현은 #11의 사용자별 잠금과 동일한 범위로 `uid-<effective UID>`를 사용한다. `arg_cgroup_observe()` 및 재검증을 포함한 `arg_cgroup_sample()`의 `populated`를 사용한다.
- 핵심 코드 — `src/controller.c`의 `policy_may_have_unobserved_write()`, `check_exit()`, `publish_exit()`, `arg_controller_destroy()`.

## 주요 변경 사항

- 실제 제품의 진입점과 Controller를 추가했다. [src/main.c](../src/main.c), [src/controller.c](../src/controller.c), [include/controller.h](../include/controller.h)
- Controller 요청·스냅샷·워커 테스트를 추가하고 기존 CLI PTY의 비대화형 실패 검사를 새 진입점에 맞췄다. [tests/test_controller.c](../tests/test_controller.c), [tests/Makefile](../tests/Makefile), [tests/test_pty_cli.py](../tests/test_pty_cli.py)

## 검증 결과

WSL2 Ubuntu 24.04.4 LTS 일반 사용자 세션, Linux 6.18.58.1, GCC 13.3, systemd 255, cgroup v2에서 확인했다. 작업 브랜치는 `feature/22-controller`이며 GitHub의 `dev`와 HEAD는 `bbe4348cddeb0be5ff21c009fdbb8afee6e8fd96`이었다.

저장소 루트에서 다음 명령을 실행했다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean && make
./arg --help
make -f tests/Makefile tests/.build/test_controller && tests/.build/test_controller
make -f tests/Makefile test
git diff --check
```

- 의존성 확인, 클린 빌드, Help 및 전체 회귀가 통과했다. 전체 회귀는 C 실행 파일 11개와 Python PTY 테스트 24개였다. 샌드박스 안에서는 기존 State I/O 테스트가 디렉터리 초기화 중 실패했다. WSL2 일반 사용자 권한으로 샌드박스 밖에서 전체 회귀가 통과했다.
- 집중 C 테스트는 차단된 워커 작업 중에도 `pump()`가 반환되는지, 같은 요청 ID의 Pending·Mismatch·부분 완료를 게시하는지, 롤백 확인 및 롤백 불가 사유를 옮기는지, 조회 실패·점유 상태에서 종료를 보류하는지 확인했다. D-Bus와 점유 결과는 이 테스트에서 모의했다.
- 변경 소스를 GCC `-fanalyzer -Wall -Wextra -Werror`로 컴파일했다. Controller 테스트와 링크된 모듈을 `-fsanitize=address,undefined`로 다시 빌드해 일반 사용자 세션에서 실행했고 진단 없이 통과했다. 샌드박스 안의 LeakSanitizer는 스레드 검사에 실패했다.

실제 제품 PTY 검증에서는 다른 ARG 프로세스와 Unit, 기존 관리 cgroup이 없음을 확인한 뒤 임시 XDG 상태 디렉터리를 사용했다. 제품의 가중치는 각 형제 slice의 `ControlGroup`을 확인한 뒤 그 경로의 커널 파일에서 읽었다.

```bash
systemctl --user list-units --all 'arg*'
systemctl --user show arg-agent.slice arg-app.slice -p ControlGroup
./arg
```

| 실제 요청 | Agent `cpu.weight` | App `cpu.weight` |
| --- | ---: | ---: |
| Balanced | 100 | 100 |
| Weight to App | 100 | 400 |
| Weight to Agent | 400 | 100 |
| Custom 51% Agent | 255 | 245 |

- Main 화면, Registry Unknown, Run 사용 불가, Keep Programs 거절, 두 그룹의 빈 Monitor 화면을 확인했다. 설치·Retry 직접 호출의 거절과 이전 상태·ID 보존은 집중 C 테스트에서 확인했다.
- 테스트 전용 계측으로 첫 `SetUnitProperties` 호출 전에 3초를 기다렸다. 커널 값이 아직 100인 시점에 Pending, Resize와 화면 이동을 확인한 뒤 실제 D-Bus 요청이 App 가중치 400을 적용했다. 지연을 넣지 않은 제품 PTY에서도 별도로 가중치 적용을 확인했다.
- 두 번째 Controller가 잠금 오류로 종료했다. 첫 Controller는 Stop All에서 터미널 모드를 복구했다. 테스트가 만든 빈 형제 slice를 제거한 뒤 다시 실행해 잠금 해제, Custom 모드 복원, 새 slice의 255/245를 확인했다. 검증 마지막에 테스트가 만든 빈 Unit의 소유권, 점유 및 하위 디렉터리를 확인하고 제거했다.
- 잘못된 사용자 D-Bus 주소로 시작한 별도 PTY에서 실제 연결 오류, 실패 종료, 터미널 복원과 잠금 해제를 확인했다.
- 1차 테스트 후 최신 #22 본문을 다시 읽고 GitHub `dev` 기준 변경, 미커밋 파일, 정상·오류 경로 및 1차 범위를 대조했다.

### 정책 Pending 중 종료 보완 검증

- 수정 전 — 준비 단계가 소유권 불일치로 계속 `ARG_BUSY`를 반환하는 집중 테스트에서 Stop All 수락 검사가 실패했다. Cgroup Manager 연결 자체와 Resource Controller 생성에 실패하는 경우에는 기존 오류 종료 경로가 있었다.
- 수정 후 — 집중 C 테스트에서 소유권 실패가 반복된 뒤 Stop All 요청을 수락하고, 확인 실패를 게시한 상태에서 TUI 오류 반환과 잠금 해제를 확인했다. `cpu.weight` 읽기 오류만 주입한 경우에는 정책 요청이 실패하고 커널 검증이 Pending인 상태에서도 소유권·무점유 확인을 마친 Stop All이 성공했다. 미확정 롤백 중에는 경쟁 정책과 종료 요청을 Busy로 거절했다.
- WSL2 사용자 세션의 임시 상태 디렉터리에서 PTY를 실행했다. 소유권 오류를 주입한 제품 바이너리는 재확인 로그를 남기고 Stop All 확인 실패를 표준 오류에 쓴 뒤 종료 코드 1로 터미널 모드를 복원했다. 소유권을 주입한 검증에서는 ARG Unit이 없음을 전후로 확인했다.
- 정상 `./arg`에서는 Weight to App 적용 후 실제 커널의 Agent/App `cpu.weight`가 `100/400`이었다. Stop All은 종료 코드 0으로 터미널을 복원했다. 검증 후에는 테스트가 만든 빈 slice만 확인해 제거했다.
- 보완 범위에서 클린 빌드와 전체 C·PTY 회귀, Controller 집중 테스트, GCC `-fanalyzer -Wall -Wextra -Werror`, ASan·UBSan, `git diff --check`를 다시 수행했다.

## 미검증 및 2차 통합

- 담당 B와 #12의 초기·Run 직전 탐색 API, 최신 결과의 유효 기간, 결과 소유권과 복사 시점을 합의한다. Controller에는 기존 Program ID·그룹, Presence·Executable·Runtime, 구체적인 실패 사유와 검증된 절대 실행 경로 및 런처 데이터가 필요하다.
- 담당 A와 #17·#21의 실행 수락과 확인된 Running 이벤트, 안정적인 Instance ID, PID·시작 시각, scope Unit·ControlGroup·generation, 소유권·점유 확인 및 선택 Stop 완료 조건을 합의한다. scope 생성은 같은 owner와 `arg_cgroup_description()`을 사용하고 직접 자식의 `waitpid()` 책임을 PID별 한 곳에 둔다. 기존/외부 Unit 처리 및 관리 대상 스냅샷의 생산자도 합의 대상이다.
- 실제 Agent·App Run, 자연 종료, 선택 Stop, 실행 중 scope의 CPU·메모리 측정과 시연 대상의 소속 검증은 #12·#17·#21 연동 뒤 수행한다. 필요한 App scope 재편입은 #20과 연결한다. 자동 설치와 Keep Programs·복구는 후속 범위다.
- 가중치 화면은 정책 작업에서 마지막으로 관측한 커널 값을 보여 준다. 외부 가중치 변경의 상시 감지는 이번 범위에 포함되지 않는다. 준비 단계의 일반 `RETRY`, `IO`, `BAD_DATA` 진단에는 조회 실패와 불명확한 Unit 생성 응답이 섞일 수 있다. 이 경우와 기록된 미확정 적용·롤백의 경우에는 재확인을 유지한다. 모든 준비 실패에서 종료를 허용하려면 담당 모듈이 미확정 mutation 여부를 별도로 제공해야 한다.
