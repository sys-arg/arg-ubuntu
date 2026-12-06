# Controller MVP 로컬 통합 변경 기록

## 관련 Issue

- [#22 Controller 이벤트 루프와 UI·백엔드 통합](https://github.com/sys-arg/arg-ubuntu/issues/22) · [#22 공개 인터페이스 연동 합의](https://github.com/sys-arg/arg-ubuntu/issues/22#issuecomment-7436134500) · [#37 Controller–TUI 공개 계약](https://github.com/sys-arg/arg-ubuntu/issues/37).
- 필수 선행 #10·#11·#14·#16·#19·#37은 GitHub에서 Closed·Completed 상태를 확인했다. Codex CLI와 Google Chrome은 발표용 실행 대상이다. 자동 설치와 Keep Programs는 후속 범위다. [#45 검증 범위](https://github.com/sys-arg/arg-ubuntu/issues/45#issuecomment-7350317531) · [#46 MVP 범위](https://github.com/sys-arg/arg-ubuntu/issues/46).

## 통합 기준

| 항목 | SHA 및 상태 |
| --- | --- |
| `origin/dev` | `56caaaf63c05fc91a06802538bfe0804c41ad4ed`. GitHub `dev`와 일치하고 PR #52가 이미 반영됐다. |
| `refs/review/pr-50` | `509c6f4a2f2ef05e649133028b53a50e53a35ce4`. GitHub에서 열린 PR의 HEAD와 일치했다. |
| `refs/review/pr-53` | `d7ffe0aa5ac908aa409f81b56271d9d1874d9781`. GitHub에서 열린 PR의 HEAD와 일치했다. |
| 로컬 백엔드 결합 | `f72eaf35733977331a204262c2a2e3648cf0d577`. PR #50으로 fast-forward 후 PR #53을 결합했다. |
| Controller 변경 | 위 기준 위의 별도 커밋. 문서와 Controller 소스·테스트를 포함한다. |

두 PR의 충돌은 `tests/Makefile`의 opt-in 검증 대상과 `tests/test_cgroup_manager.c`의 재편입·종료 확인 호출을 모두 살려 해결했다. Controller 변경의 제품 진입점과 공개 계약은 기존 `main.c`, `controller.h`, `controller_view.h`를 사용한다. 루트 Makefile은 기존 `src/*.c` 규칙으로 백엔드를 링크한다. [PR #50](https://github.com/sys-arg/arg-ubuntu/pull/50) · [PR #52](https://github.com/sys-arg/arg-ubuntu/pull/52) · [PR #53](https://github.com/sys-arg/arg-ubuntu/pull/53).

## 기존 Controller 재사용

- `52e92dd..f659bee`에서 Controller 제품 및 집중 테스트·PTY에 해당하는 변경을 가져왔다. Run 요청 ID와 Instance ID 연결, 다중 인스턴스 레코드, 최신 Registry 재탐색, 5초 확인 기한, 비차단 poll, 워커에서 메인으로 넘어가는 스냅샷 소유권을 재사용했다.
- 제품 Run을 시험 전용으로 제한하던 조건을 해제했다. 이미 반영된 CPUWeight·Registry 연동과 PR #52의 App Scope 구현은 `dev`에서, 실행·종료 구현은 고정한 PR HEAD에서 사용했다.
- 이전 후보의 누적 이탈 플래그와 Process Manager만으로 만든 Monitor 경로를 최신 관측과 Lifecycle Manager의 스냅샷으로 대체했다. 프로그램 조회는 각 레코드별로 진행하고, 종료·정리 결과는 해당 요청의 Lifecycle 상태에서 확인한다.

## 구현한 기능

- **Run 및 Registry** — `run_program()`이 최신 Ready 세대로 `arg_process_launch()`를 호출한다. 수락된 Instance ID를 요청에 연결하고, `observe_run_result()`가 5초 내 확인된 Running을 결과로 게시한다. 확인 기한 이후에도 해당 인스턴스를 계속 관찰한다.
- **App Scope 및 Lifecycle** — `poll_launches()`가 실행 때 복사한 Registry 세대와 Chrome 네이티브 파일의 device/inode, Process Manager의 이탈 관측을 `arg_app_scope_reconcile()`에 전달한다. 이동 가능성이 있었으면 Process Manager를 다시 poll한다. Lifecycle에는 기존 `ArgLifecycleSource` 어댑터로 관측을 준다. 동일 워커에서 직렬 실행하고 직접 자식 회수는 Process Manager가 담당한다.
- **Monitor** — `snapshot_processes()`에서 `arg_lifecycle_scopes()`의 값과 경로를 복사한다. PID 상태와 scope 점유 상태를 각각 반영한다. PID만 미확인인 경우 소유·점유가 확인된 scope의 통계는 계속 수집한다. 메인 스레드의 기존 Monitor가 CPU 사용률, CPU Share, 메모리, Running 수와 측정 scope 수를 집계한다.
- **선택 Stop·Stop All·Exit** — `request_stop()`과 `request_exit()`에서 공개 종료 API를 호출하고 요청 ID를 보존한다. StopUnit의 수락과 실제 종료·정리를 구분하고, 전송 직후 오류가 반환돼도 백엔드가 보고한 진행 상태를 계속 관찰한다. Stop All 부분 실패와 개별 오류를 표시하고 새 요청에 다시 대상을 조회한다. Lifecycle과 Process의 종료 관측, 관리 계층 점유 확인 및 객체 정리 후 TUI가 종료된다.
- **Activity Log** — 요청 수락, 실행 상태 전이, 실패 단계·errno, Stop 및 Exit 결과를 기존 로그에 보낸다. 같은 인스턴스에 연속해서 게시된 동일 상태·진단은 중복 기록하지 않는다. [Controller 핵심 코드](../src/controller.c).

## 주요 변경 사항

- 제품 워커 통합, Run·Stop·Exit 이벤트, Monitor 스냅샷과 Activity Log. [src/controller.c](../src/controller.c)
- Registry 재탐색 및 5초 기한, 다중 인스턴스, Monitor 수명과 집계, 이탈·재편입, 선택 Stop 수락 및 오류, Stop All 부분 실패와 정리 재시도. [tests/test_controller.c](../tests/test_controller.c)
- 테스트 백엔드에 연결한 실제 Controller와 ncurses의 입력·Resize, 요청 Pending 표시 및 정상 종료 시 터미널 복원 검증. [tests/test_pty_controller.py](../tests/test_pty_controller.py) · [tests/Makefile](../tests/Makefile)

## 검증 결과

Ubuntu 24.04.4 LTS WSL2 x86-64 일반 사용자, Linux 6.18.58.1, GCC 13.3.0, GNU Make 4.3, Python 3.12.3, libsystemd 255, cgroup v2 환경에서 실행했다.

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
git diff --check
```

- 의존성 확인, 기본·`-Werror` 클린 빌드, `./arg --help`, C 실행 파일 16개와 Python PTY 25개가 통과했다. 컴파일 및 Makefile 레시피 경고는 없었다. 전체 회귀에 CPUWeight, Registry, Monitor 및 각 백엔드 테스트가 포함된다. 세 검증 도구는 빌드했다.
- 격리된 Controller 집중 테스트와 PTY 집중 테스트 4개가 통과했다. 제품의 Controller·Monitor·TUI를 테스트용 Registry·실행·종료·cgroup 백엔드에 연결한 결과다. 실행 중 조회·재편입 오류의 격리, Stop 전송 후 오류, Exit 부분 실패 및 객체 정리 실패의 재시도, TUI 입력·Resize와 터미널 복원을 확인했다.
- Controller 및 집중 테스트의 GCC `-fanalyzer -Werror`와 격리 집중 테스트의 ASan·UBSan·LeakSanitizer가 통과했다. 샌드박스에서 실패한 Registry 테스트의 State I/O 초기화와 LeakSanitizer 스레드 검사는 샌드박스 밖 일반 사용자 권한으로 재실행해 통과했다.
- 1차 회귀 후 최신 #22 본문, GitHub `dev`, 백엔드 결합 기준 대비 Controller diff 및 `origin/dev` 대비 통합 diff를 대조했다. Controller 구현의 별도 동료 리뷰와 실제 GUI·systemd/cgroup 인수, 제품 성능 측정은 남아 있다.

## 백엔드 수정 이후 확인할 사항

| 관련 리뷰 | 재검증 조건과 Controller 영향 |
| --- | --- |
| [PR #50 재리뷰](https://github.com/sys-arg/arg-ubuntu/pull/50#pullrequestreview-6209307663) | Chrome 재편입 후 재이탈하고 launcher가 회수되거나 원래 scope가 비면 최신 이탈 증거가 누락될 수 있다. 이탈 감지, 재편입과 Running 복구를 다시 확인한다. `pidfd_open()` 직후 cgroup이 바뀐 메인이 실제 종료한 뒤에도 해제가 막힐 수 있다. 자연 종료·객체 해제·Exit를 다시 확인한다. |
| [PR #53 독립 리뷰](https://github.com/sys-arg/arg-ubuntu/pull/53#pullrequestreview-6209177533) | Unit이 여전히 active이거나 pidfd 없이 메인이 생존하는 경우의 종료 오판, 이탈 후 메인이 실제 종료한 경우의 정리 실패를 재검증한다. Stop 수락 뒤 Unit 교체·scope 조회 실패 시 관찰 기한과 재요청을 확인한다. StopUnit 전송 직후 스냅샷 할당 실패에서도 수락·진행·최종 결과가 같은 요청 ID에 유지되는지 확인한다. |

현재 공개 API로 Controller 호출과 보수적인 결과 게시가 가능하다. 알려진 결함은 각 백엔드의 관측·정리 동작에 있으므로 이번에 제안하는 공개 API 변경은 없다.

수정된 PR HEAD가 머지되면 최신 `dev`에서 Controller 커밋만 적용해 검증한다. 아직 미병합이면 최신 `dev` 기반의 별도 임시 Worktree에 미병합된 수정본과 Controller 커밋을 적용해 재검증한다. Controller PR은 백엔드가 병합된 `dev`를 기준으로 Controller 커밋과 검증 기록으로 구성한다.

#23 인수에서는 전용 Ubuntu 일반 사용자 GUI 세션과 독립 프로필로 Codex xterm과 Chrome 창을 띄운다. 실제 메인 PID/start time, systemd `ControlGroup`, `/proc/<pid>/cgroup`, `cgroup.procs`를 대조한 뒤 실행 중 `cpu.weight`, `cpu.stat`, `memory.current`와 UI를 비교한다. Chrome 이탈·재편입, 자연 종료, 선택 Stop, Stop All 및 정상 Exit까지 확인하고 해당 커밋의 증거를 기록한다. [#23 인수 기준](https://github.com/sys-arg/arg-ubuntu/issues/23) · [인수 절차](acceptance-tests.md).
