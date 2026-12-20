# 실행 인스턴스 생명주기 관리

## 작업 범위와 선행 상태

- 담당 [Issue #21](https://github.com/sys-arg/arg-ubuntu/issues/21)의 최신 본문과 [최소 생명주기 연동 제안](https://github.com/sys-arg/arg-ubuntu/issues/21#issuecomment-7375986872)을 기준으로 구현한다.
- 필수 선행 #10·#11은 GitHub에서 Closed·Completed 상태를 확인했다. 시작 기준은 `dev`의 `5a534bdbfa60bbd25b14bd7f391973a0f56d5173`이다.
- [Issue #37의 합의](https://github.com/sys-arg/arg-ubuntu/issues/37#issuecomment-7302107570)와 적용된 [공용 상태](../include/arg_types.h), [Controller View](../include/controller_view.h), [Monitor 입력](../include/monitor.h)을 유지한다.
- 초기 VM 검증은 #17·#20을 별도 통합 디렉터리에서 조합했다. 리뷰 수정에서는 두 모듈이 병합된 dev `1b44e6f5568dc44b21171a4e68e4e19c36bd9591`을 반영했다. [PR #50](https://github.com/sys-arg/arg-ubuntu/pull/50)의 수정된 Process Manager와 [PR #52](https://github.com/sys-arg/arg-ubuntu/pull/52)의 App scope를 사용한다.
- Keep Programs, 저장된 인스턴스 복원과 재실행 복구는 MVP 이후 범위다. 현재 메모리상의 인스턴스를 관리하며 복구 성공을 게시하지 않는다.

## 소유권과 호출 방식

[lifecycle_manager.h](../include/lifecycle_manager.h)의 `ArgLifecycleSource`는 실행 소유자의 최신 인스턴스 레코드를 값으로 복사한다. PID·경로를 사용자 입력으로 등록하는 인터페이스가 아니다.

기존 Controller의 단일 백엔드 워커가 Registry, Cgroup Manager, Resource Controller, Process Manager 및 Lifecycle Manager를 직렬로 사용한다. 별도 스레드나 D-Bus Manager를 만들지 않는다. 직접 자식의 `waitpid()`는 #17의 `arg_process_poll()`만 담당한다. Lifecycle Manager는 pidfd로 실제 메인 종료를 관찰하며 자식을 회수하거나 PID에 신호를 보내지 않는다.

[lifecycle_process_adapter.h](../include/lifecycle_process_adapter.h)는 #17의 `ArgProcessInfo`를 복사한다. 수정된 PR #50이 병합된 dev에 이번 PR의 실행 소유자 증거 필드를 더한 Process Manager를 사용한다. 기본 제품은 어댑터를 포함하지 않고도 빌드되지만 Controller 연동에는 같은 헤더로 재빌드한 모듈을 사용한다.

일반 tracker의 Exited나 Failed 값은 메인 종료 증거가 아니다. `ArgLifecycleObservation.main_exited`는 같은 메인 PID/start time에 대한 실행 소유자의 명시적인 종료 증거다. 어댑터는 Process Manager가 자체 메인 pidfd 종료를 확인한 CHILD 단계의 terminal 레코드만 이 사실로 변환한다. `payload_not_started`는 등록 gate 미해제 또는 구조화된 pre-exec 실패 이후 자식 회수 증거이며 실행 소유자가 직접 제공한다. 테스트용 대체 source도 동일한 증거 책임을 지며 단순 상태값에서 임의로 증거를 만들면 안 된다.

첫 Process poll 전에 동기 실행이 끝나 메인 PID를 한 번도 관측하지 못한 경우에는 실행 소유자의 `invocation_exited`를 사용한다. Process Manager는 exec gate 해제 전에 직접 자식 pidfd와 UID/start time을 고정한다. 해당 커널 종료, waitpid 회수, 정상 wait 종료 상태, runner exec 확인과 오류 파이프 EOF가 모두 있어야 이 증거를 제공한다. [systemd 255의 `--scope` 동기 실행 계약](https://www.freedesktop.org/software/systemd/man/255/systemd-run.html)을 사용하는 고정 실행에 한정하며, 신호로 끝난 runner 또는 이미 알려진 메인의 수명을 대신 증명하지 않는다. Lifecycle은 이 경로에서 등록 전용 프로필이 사용 중이지 않은지도 확인한다. 미관측 Chrome이 프로필을 사용 중이면 Unknown을 유지한다. 빈 scope나 tracker 상태만으로 이 증거를 생성하지 않는다.

TUI의 `submit()`·`pump()`에서 동기 D-Bus 호출이나 프로필 정리를 기다리면 안 된다. 해당 작업은 기존 백엔드 워커에 전달한다.

## 최소 공개 API

| API | 역할 |
| --- | --- |
| `arg_lifecycle_create()` | 기존 Cgroup Manager와 실행 소유자 콜백을 차용 |
| `arg_lifecycle_poll()` | 실행 소유자의 poll·직접 자식 회수, 최신 상태 확인과 정리 진행 |
| `arg_lifecycle_count()`·`get()`·`find()` | Instance ID 기반 레코드와 상태를 값으로 조회 |
| `arg_lifecycle_stop()` | 최신 대상을 확인하고 선택 Stop 요청 |
| `arg_lifecycle_stop_all()`·`stop_all_status()` | 최신 관리 대상에 대한 Stop All과 해당 요청 결과 조회 |
| `arg_lifecycle_scopes()` | 기존 Monitor용 scope 스냅샷 차용 |
| `arg_lifecycle_destroy()` | 종료·정리가 모두 확인된 후 해제, 미확인 대상이 남으면 `ARG_BUSY` |

종료한 인스턴스 레코드는 오류와 결과를 조회할 수 있도록 보존한다. 활성 목록에서는 `termination_confirmed`인 항목을 제외한다. Monitor용 스냅샷에서는 이미 제외한다. 스냅샷의 배열과 경로는 다음 변경 호출 시작 전까지만 유효하므로 Controller는 메인 스레드로 전달할 때 복사한다. 게시용 메모리 할당이 실패하면 이전 스냅샷을 최신 성공 결과로 제공하지 않는다.

## 선택 Stop과 Stop All

선택 Stop은 등록한 ID를 다시 찾아 최신 tracker·PID/start time·UID와 원래 Unit·cgroup 동일성 및 ARG 소유권을 확인한다. 기존 `arg_cgroup_stop()`을 사용하며 외부 Unit이나 다른 PID를 이름으로 종료하지 않는다. 이탈한 Chrome은 #20에서 재편입한 뒤 #17을 다시 poll해야 Stop을 허용한다.

`stop_available`은 UI 힌트다. 실패 상태에서도 안전한 제어 대상이 남았는지 확인하지만, 이미 Stop이 진행 중이거나 종료가 확인된 대상에는 중복 Stop을 보내지 않는다.

- 선택 Stop의 `ARG_OK`는 생명주기 모듈이 요청 또는 불확실한 전송의 관찰을 시작했다는 의미다.
- `stop_accepted`는 실제 D-Bus 수락 응답이다. 수락만으로 종료를 확정하지 않는다.
- `stop_pending` 동안 재전송하지 않는다. 10초가 되기 전에 실제 종료와 정리 완료까지 확인해야 해당 요청을 성공으로 확정한다. 기한 이후 첫 poll에서 종료가 확인돼도 요청은 STOP/ETIMEDOUT이며 현재 인스턴스는 Exited·정리 완료가 될 수 있다. 과거 종료 시점을 추정해 요청을 성공으로 바꾸지 않는다. 기존 systemd job은 취소하지 않으며 명시적인 새 요청에서 최신 대상을 재검증한다.
- `ArgLifecycleInfo.stop`은 최신 비중복 Stop 시도의 결과다. `requested`로 시도 유무, `result=ARG_BUSY`로 진행, `ARG_OK`로 종료·정리 완료, 그 밖의 결과로 실패를 구분한다. 최종 `stage/system_errno/error`는 후속 관측 오류나 뒤늦은 자연 종료로 지워지지 않으며 해당 대상의 새 Stop 시도에서 초기화한다. 현재 상태 진단인 `info.stage/system_errno/error`와 구분해 읽는다.
- 요청 기한과 실패 이력은 현재 상태를 덮지 않는다. 관측 오류가 회복돼 tracker·메인·cgroup이 다시 정상으로 확인되면 `get/find`와 Monitor 입력은 Running·현재 관측 진단을 게시하고 이전 요청의 실패만 `info.stop`에 유지한다. 실제 현재 조회 실패·정리 실패는 계속 Unknown·Cleanup Failed로 표시한다.
- Stop All은 현재 레코드에서 종료와 정리가 확인된 항목만 제외하고 대상을 다시 구성한다. 안전한 대상부터 처리하며 미확인·실패 대상이 하나라도 남으면 전체 성공을 게시하지 않는다.
- 원래 Unit이 inactive 또는 MISSING이고 메인이 아직 살아 있으면, Stop 기한 만료 이후 현재 상태는 `Unknown`으로 게시한다. `Stopping`은 진행 중 요청이 있을 때만 유지하며, 이전 `info.stop`의 `STOP/ETIMEDOUT`과 종료 미확정·프로필 보존은 유지한다. Unit 조회 도중 기한이 지나도 같은 poll에서 갱신한다.
- 새 Stop All에 이미 종료됐지만 정리가 남은 대상이 들어오면, 그 배치의 정리 결과와 10초 관찰 기한을 별도로 관리한다. 이전 선택 Stop의 실패는 `info.stop`에 보존하고 새 배치에 귀속시키지 않는다. 진행 중 선택 Stop을 포함하면 기존 요청 기한을 연장하거나 Stop을 중복 전송하지 않는다. 정리만 남은 대상도 기한 후에는 배치 실패를 확정하며 늦은 정리 성공으로 그 결과를 바꾸지 않는다.
- Stop All 결과는 해당 요청의 결과다. Controller가 요청 ID와 연결하고, 이후 새 실행이 있었다면 다음 Exit에서 새 Stop All을 요청해야 한다. 진행 중에는 새 Run을 수락하지 않는다.
- Stop All의 `completed`는 그 요청에서 종료·정리를 기한 내 확인한 성공 대상 수다. `failed`에는 기한을 넘겨 실제 종료된 대상도 포함한다. 따라서 모든 대상의 현재 `cleanup_complete=true`여도 기존 요청의 `result=ARG_FAILED`·`all_programs_stopped=false`는 유지될 수 있다. 명시적인 새 Stop All은 이미 종료·정리된 대상을 제외하며, 남은 대상이 없으면 0개 대상으로 성공한다. 이전 개별 Stop의 실패 이력은 그대로 남는다.
- Unit 교체·scope 샘플 오류 등으로 관찰이 중단돼도 10초 기한을 적용한다. 만료 시 pending을 해제하고 `info.stop`에 Stop/`ETIMEDOUT`과 마지막 백엔드 원인 오류를 보존한다. 이후 poll의 현재 관측 진단은 변할 수 있지만 요청의 최종 결과는 유지한다.
- 종료 요청 추적과 Monitor 스냅샷 생성은 분리한다. 요청 전송 뒤 스냅샷 할당이 실패해도 Stop의 수락 결과와 `get/find`·`stop_all_status` 추적은 유지한다. `arg_lifecycle_scopes()`가 `ARG_UNAVAILABLE`을 반환하므로 Controller는 Monitor 게시 오류를 별도로 처리한다. `poll()`이 스냅샷 오류를 반환해도 이미 수락한 요청을 취소한 것으로 해석하지 않는다.

## 종료 확인과 상태 의미

`termination_confirmed`는 다음 조건을 함께 확인한 뒤 게시한다.

1. 확인한 메인 pidfd의 종료 상태 또는 신뢰된 실행 소유자가 제공한 동일 메인의 명시적 종료 증거. 관측 메인이 없는 경로는 명시적인 미실행 증거 또는 위 동기 실행 종료 증거와 등록 전용 프로필 미사용 확인을 요구한다.
2. 해당 직접 자식의 회수.
3. 원래 ARG scope의 커널 점유와 PID 목록이 비었거나 디렉터리가 제거됨.
4. Unit이 비활성이거나 제거됨. 제거는 명시적인 D-Bus `GetUnit`의 `NoSuchUnit` 응답으로 확인한다.

커널 디렉터리 조회 실패를 Unit 제거로 해석하지 않는다. 조회 오류, 바뀐 PID/start time, 교체된 Unit, 확인되지 않은 이탈은 Unknown으로 남는다. 원래 인스턴스의 Unit을 다른 Unit으로 자동 대체하지 않는다.

pidfd는 현재 cgroup 소속과 별개로 동일 메인의 수명을 관찰한다. 메인이 살아 있을 때의 이탈은 제어를 거부하는 근거지만, 그 메인의 실제 종료가 확인되면 재편입 없이 나머지 종료 조건을 검증한다. tracker의 Exited는 위 조건을 충족하기 전 Unknown으로 표시하며 Monitor 집계에서도 조기 제외하지 않는다.

자연 종료, 실패 종료, 종료 진행, 정리 실패를 기존 Exited·Failed·Stopping·Cleanup Failed로 구분한다. PID 확인만 실패했을 때 기존 scope 세대를 유지하며, 소유·점유가 확인된 scope의 통계는 계속 제공한다. 불확실한 후보는 Monitor에서 Unavailable이 되도록 전달하고 외부·교체 Unit은 제외한다.

## 프로필과 자원 정리

[state_manager.c](../src/state_manager.c)는 #17이 만든 `arg/launch-<인스턴스ID>/profile`만 다룬다. 실행 레코드가 살아 있을 때 사용자 소유의 비공개 디렉터리를 파일 디스크립터로 고정한다.

종료가 확인된 뒤에도 같은 UID 프로세스의 명령행에서 프로필 사용 여부를 확인한다. 조회가 불가능하거나 사용 중이면 삭제하지 않고 Cleanup Failed를 게시한다. 삭제는 디렉터리 FD를 기준으로 수행하며 심볼릭 링크를 따라가거나 다른 파일시스템을 순회하지 않는다. 등록된 절대 runtime/arg/launch 경로를 다시 열어 고정된 launch와 profile의 device·inode·UID 및 비공개 권한을 대조한다. 사용 여부 조회 전후와 삭제 단계에서 바인딩을 재확인하며 불일치 시 ESTALE로 거절한다. launch 전체 이동 및 원래 위치의 교체는 이동 원본·교체본 모두 보존한다. 일반 Chrome 프로필·사용자 문서·외부 프로세스는 대상이 아니다.

`arg_state_profile_unused()`는 동일 등록 경로와 프로필 사용 여부의 읽기 전용 검증이며 삭제하거나 PID 종료 증거를 만들지 않는다. private profile이 없는 Agent는 NULL로 전달한다.

프로필 정리가 끝나면 #17의 기존 session 해제가 빈 launch 디렉터리를 정리한다. Lifecycle Manager와 Process Manager의 정리가 완료되기 전에는 Controller 잠금을 해제하거나 종료 성공을 게시하면 안 된다.

메인 종료를 확인한 pidfd는 종료 증거를 값으로 보존한 뒤 닫고, 정리가 완료되면 프로필·launch 디렉터리 FD도 해제한다. 이후 반복 poll은 FD를 다시 열지 않는다. 종료 이력과 최초 실행 실패의 `launch_result`·`launch_errno`·`launch_stage`는 유지하며, `launch_stage`는 #17 `ArgLaunchStage` 값이다. Failed 실행의 원인을 정리 성공으로 덮지 않는다.

Process Manager는 부모의 exec gate 등록·전송 실패 진단도 보존한다. 구조화된 자식측 pre-exec 실패 보고가 있으면 gate 중단보다 선행하는 해당 원인을 우선하며, 그 외에는 부모 gate 원인을 유지한다. 최신 Unit 관측 오류는 `cgroup_error`에 별도로 남기므로 최초 실행 실패와 구분해 조회한다.

## 현재 검증

Ubuntu 24.04 ARM64 컨테이너의 일반 사용자, GCC 13에서 C11·`-Wall -Wextra -Werror`로 검증했다. 초기 구현의 C 14개·PTY 24개와 구분해, 최신 dev를 반영한 리뷰 수정본은 제품 클린 빌드·C 테스트 실행 파일 17개·PTY 테스트 24개 및 CLI·검증 도구 3개 빌드를 통과했다.

- 실제 `fork`·pidfd와 지정된 소유자의 `waitpid`를 사용해 자연 종료, 선택 Stop, Stop All 실패·재시도, 중복 요청, 회수 전 좀비 상태, 외부 자식 보호와 메모리 할당 실패를 확인했다.
- D-Bus fixture와 테스트용 cgroup 파일로 Unit 상태·InvocationID·커널 점유·조회 권한·타임아웃을 대조했다. 실제 커널 오류를 주입한 결과로 간주하지 않는다.
- 프로필 사용 중 삭제 거부, 경로 교체 거부와 외부 파일을 가리키는 심볼릭 링크의 안전한 정리를 확인했다.
- Lifecycle 단위·Process/Lifecycle 결합·State의 ASan·UBSan·누수 검사를 수행했다. 1차 수정의 Lifecycle·State·Cgroup 분석에 더해 재리뷰 수정에서는 Lifecycle·State·Process·Session의 GCC `-fanalyzer -Werror`를 통과했다.
- PR #50 병합 기반에 이번 실행 소유자 증거 필드를 추가한 Process Manager 어댑터를 결합 검증했다. 이 검사는 실제 GUI 통합 인수 성공을 의미하지 않는다.

실제 VM용 선택 검증 도구는 [verify_lifecycle.c](https://github.com/sys-arg/arg-ubuntu/blob/cb4d3b5cac1edb976bb855b390bd2ee177af6de4/tests/verify_lifecycle.c)다. GUI 자연 종료에는 자기 부모 검증기가 실행한 Chrome PID/start time·UID·프로필·창 소유자를 다시 확인하고 `WM_DELETE_WINDOW`를 보내는 테스트 전용 보조 코드를 실행 파일에 포함한다. 제품 코드에서 해당 동작을 사용하지 않는다.

컨테이너의 저장소 루트에서 다음 명령을 실행했다. 실제 User Manager·GUI 실측과 구분한다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean
make CFLAGS='-std=c11 -Wall -Wextra -Werror'
make -f tests/Makefile clean
make -f tests/Makefile test CFLAGS='-std=c11 -Wall -Wextra -Werror'
```

## 1차 리뷰 수정 회귀

2026-12-06 KST에 `d7ffe0a` 대상 Request Changes의 P2 4건과 P3 3건을 수정했다. 공개 조회/제어 함수는 유지하며, source의 종료 증거와 실패 진단 필드 및 수락 뒤 스냅샷 실패 계약을 보완했다.

- [test_lifecycle_manager.c](https://github.com/sys-arg/arg-ubuntu/blob/cb4d3b5cac1edb976bb855b390bd2ee177af6de4/tests/test_lifecycle_manager.c): active Unit에서 tracker의 Exited 집계 제외 방지, pidfd 확보 거부와 살아 있는 메인·잘못된 tracker 상태, 늦은 명시적 종료 증거와 미실행 증거, 실행 실패 진단 보존을 확인했다.
- 같은 테스트에서 Unit 교체와 샘플 거부 이후 11초 경과 시 pending 해제·마지막 오류 보존·새 Stop All 요청을 확인했다. Stop 전송 직후 및 종료 상태 갱신 시 `calloc()` 실패를 주입해 요청 수락·완료 추적과 스냅샷 Unavailable이 분리되는지 확인했다.
- [test_lifecycle_process.c](https://github.com/sys-arg/arg-ubuntu/blob/cb4d3b5cac1edb976bb855b390bd2ee177af6de4/tests/test_lifecycle_process.c): dev의 실제 Process Manager·Session Manager와 어댑터를 연결했다. 실제 fork/exec·procfs·pidfd·지정된 `waitpid`를 사용하고 cgroup/Unit만 fixture로 제어한다. 이탈한 메인 생존 중 원래 scope 소멸, 재편입 없는 자연 종료, Lifecycle의 첫 관찰 전에 끝난 메인의 명시적 종료 증거, 실제 exec 실패, 재편입 뒤 선택 Stop과 정상 Agent 유지·Monitor scope 1개를 확인했다.
- 선택 Stop 뒤 두 Manager의 메인 FD와 Lifecycle 프로필 FD가 해제돼 FD가 4개 감소함을 확인했다. 종료 기록과 다른 실행은 유지되며 테스트 종료 뒤 잔여 FD·자식이 없다. 재사용한 #17 fixture의 잘못된 소속은 App에만 적용해 정상 Agent 관찰과 분리했다.
- [verify_lifecycle.c](https://github.com/sys-arg/arg-ubuntu/blob/cb4d3b5cac1edb976bb855b390bd2ee177af6de4/tests/verify_lifecycle.c)는 개별 재편입 실패를 해당 PID·단계·errno로 기록하고 다른 인스턴스의 관측을 계속한다. 전체 Process Manager poll 실패와 개별 복구 실패를 구분한다.

Lifecycle 단위 및 Process/Lifecycle 결합 회귀의 ASan·UBSan·LeakSanitizer, Lifecycle·State·병합된 Cgroup Manager의 GCC `-fanalyzer -Werror`를 통과했다. 실제 GUI·라이브 systemd/cgroup 이동·종료 실측과 Controller–TUI 인수는 이 리뷰 수정본으로 재실행하지 않았다. 아래 VM 기록은 수정 전 고정 버전의 결과다.

## 재리뷰 수정 회귀

2026-12-06 KST, `eeb80c1` 재리뷰의 P2 3건을 수정했다. 앞 절의 FD 4개 감소는 1차 수정 시점이며, 이번에는 직접 자식 pidfd도 종료 시 닫아 선택 Stop 후 5개 감소를 확인했다. 전체 종료 뒤 잔여 FD·자식이 없고 다른 Agent는 계속 Running이다.

- [test_lifecycle_process.c](https://github.com/sys-arg/arg-ubuntu/blob/cb4d3b5cac1edb976bb855b390bd2ee177af6de4/tests/test_lifecycle_process.c): 첫 Process poll 전에 payload가 0으로 종료하거나 exec된 runner가 payload 없이 42로 끝난 경우를 재현했다. `main_pid=0`에서도 실행 소유자의 동기 종료 증거와 나머지 종료 조건을 결합해 정리·Stop All·Manager 파괴가 완료된다. 반대로 미관측 Chrome이 전용 프로필을 사용 중인 fixture는 Unknown·프로필 보존·파괴 BUSY를 유지하고 실제 종료 후에만 완료된다.
- [test_state_manager.c](https://github.com/sys-arg/arg-ubuntu/blob/cb4d3b5cac1edb976bb855b390bd2ee177af6de4/tests/test_state_manager.c): pin한 launch 전체를 이동하고 원래 경로에 새 launch/profile을 만들었다. 미사용 조회·cleanup 모두 ESTALE로 거절하며 양쪽 파일이 보존된다. 바인딩 복구 후 정리가 성공한다.
- [test_lifecycle_manager.c](https://github.com/sys-arg/arg-ubuntu/blob/cb4d3b5cac1edb976bb855b390bd2ee177af6de4/tests/test_lifecycle_manager.c): 9,999ms pending, 10,000ms timeout, 11,000ms 이후 지속 Unit·샘플 오류 및 추가 tracker·PID 오류에서 `info.stop`의 STOP/ETIMEDOUT과 원인 오류가 유지된다. 늦은 자연 종료도 실패 이력을 지우지 않으며 새 시도 대상만 초기화된다. 정상 Stop 완료의 ARG_OK도 확인했다.

제품 클린 빌드·C 전체 17개·PTY 24개·CLI·검증 도구 3개 빌드, sanitizer 3개와 위 정적 분석을 통과했다. 실제 프로세스·pidfd·fork/exec·waitpid는 Linux 기능을 사용하며 Unit/cgroup 제어는 fixture다. 재리뷰어가 보고한 실제 WSLg 주요 시나리오 통과는 `eeb80c1` 대상의 독립 검증이며, 이번 세 수정의 라이브 실측으로 표시하지 않는다. 이번 수정본의 GUI·라이브 systemd/cgroup 및 Controller–TUI 인수는 미재실행이다. 실행 명령은 [PR 변경 기록](PR53.md#재리뷰-p2-3건-수정과-검증)에 남겼다.

## 2차 재리뷰 수정 회귀

`53b77dc2eae9475d7071346491171961adde8736` 대상 2차 재리뷰의 P2 두 건과 비차단 P3 진단을 수정했다. `lm_stop_deadline()`을 갱신 전과 완료 확정 전후에 적용해 늦은 증거·백엔드 조회·정리 I/O가 요청을 성공으로 바꾸지 않도록 했다. 과거 Stop 실패를 현재 상태에 적용하던 private 캐시는 제거하고 `info.stop`만 요청 이력을 소유하도록 했다. 공개 구조체 필드나 함수 시그니처는 추가하지 않았다.

- 선택 Stop·Stop All 각각 9,999ms 완료 성공, 10,000ms 첫 완료 관측 실패, 10,100ms 실제 시험 메인 생존 후 종료·11,000ms 첫 후속 poll의 timeout을 확인했다. 기한을 넘긴 경우에도 현재 Exited·정리 완료는 유지된다. 확인 호출 안에서 시간이 기한을 넘는 fixture도 실패한다.
- Stop All의 두 대상이 모두 늦게 끝나면 성공 0/실패 2, 하나는 기한 내 끝나고 다른 하나가 늦게 끝나면 성공 1/실패 1이다. 이후 현재 인스턴스가 모두 종료돼도 기존 요청은 실패이며, 명시적인 새 0대상 요청은 성공한다.
- Unit 교체·샘플·PID 오류로 만료한 뒤 정상 관측을 회복하면 get/find에서 Running·메인 확인·현재 errno 0을 게시한다. 과거 timeout·원인 오류는 `info.stop`에 유지한다. Stop 전송 거부나 사전 검증 실패 이력도 정상 상태를 영구히 덮지 않는다.
- 부모측 직접 자식 pidfd_open EACCES와 최초 Lifecycle poll의 Unit 조회 오류를 결합했다. FAILED/IDENTITY/EACCES 및 Lifecycle의 launch 진단이 회복·정리 후에도 유지된다. 기존 구조화된 자식측 setsid/exec 오류 우선순위도 회귀로 유지했다.

Ubuntu 24.04.5 LTS ARM64 일반 사용자·GCC 13.3에서 제품 클린 빌드, C 17개·PTY 24개, CLI와 검증 도구 3개 빌드를 통과했다. Lifecycle 단위·결합·State의 ASan·UBSan·LeakSanitizer 및 Lifecycle·Process·State의 GCC `-fanalyzer -Werror`를 통과했다. 실제 프로세스와 pidfd를 사용하는 fixture 검증이며 GUI·라이브 User Manager 실측은 이번 수정본으로 재실행하지 않았다. 재리뷰어가 확인한 실제 WSLg 결과는 수정 전 `53b77dc` 대상 결과다.

## Ubuntu VM 실제 종료 검증

이 절은 초기 PR `d7ffe0a` 시점의 고정 버전 결과이며, 위 리뷰 수정본의 새 VM 실측으로 간주하지 않는다.

2026-12-05~06 KST에 Ubuntu 24.04.4 LTS ARM64 일반 사용자 세션, systemd 255·cgroup v2, Chrome 158.0.8127.107·Codex 0.174.0을 사용했다. 추가 패키지 설치 없이 인증된 전용 Xvfb `:121`에서 순차 실행했다.

별도 통합 디렉터리에 #17의 `3754bd5fd4e808efca04fa3c6aebf430286f26d6`, #20의 `998071368dd8e9b969afcd1499ec89e4e5c9f988` 및 이번 #21 코드를 조합했다. #20의 private attach 구현과 #21의 종료 확인 구현을 함께 사용했으며 해당 결합은 이 브랜치의 제품 변경에 포함하지 않았다. 통합 트리에서도 제품 빌드·C 14개·PTY 24개를 통과했다.

```bash
# Ubuntu 통합 디렉터리의 루트
make -f tests/Makefile tests/.build/verify_lifecycle \
    CFLAGS='-std=c11 -Wall -Wextra -Werror'
# 일반 사용자 VM: 이 검증 전용 화면과 공식 Codex 사용자 경로
DISPLAY=:121 XAUTHORITY=/tmp/arg-issue21-vm/Xauthority \
    PATH="$HOME/.local/bin:$PATH" /tmp/arg-issue21-vm/verify \
    > /tmp/arg-issue21-vm/run.log 2>&1
```

최종 실행 파일 SHA-256은 `4f0d5db1acf49431057edfb3475858826ede09795adbd193053cf287dcdedefd`다. 전송은 승인된 VM만 받을 수 있는 임시 서버에서 해당 파일 하나로 제한했고 수신 직후 서버를 닫았다.

| 항목 | 실제 확인 결과 |
| --- | --- |
| 자연 종료 | Chrome PID 41097의 표시된 창을 닫은 뒤 메인 종료·자식 회수·scope 점유 해제·Unit 비활성/제거·프로필 정리를 확인 |
| 선택 Stop | Chrome PID 41283만 종료·정리하고 Codex PID 41472가 Running 및 메인 확인 상태를 유지함을 확인; Monitor 입력 scope는 1개 |
| Stop All 첫 요청 | 2개 중 Codex만 완료. Chrome PID 41559의 scope 이탈에 따른 사전 조건 실패를 Unknown·PID 단계·`EXDEV`로 보존하고 전체 성공을 거부 |
| 명시적 새 Stop All | #20 재편입과 #17 재조회 뒤 대상 1개로 새 요청. Chrome 종료·자식 회수·Unit 및 커널 scope 확인·프로필 정리 후 `all_programs_stopped=true` |
| 최종 결과 | `LIFECYCLE_CLEANUP complete=1`, `FINAL result=0`, 실행 종료 코드 0. 최종 네 인스턴스 모두 종료·정리 완료, errno 0 |
| 실행 후 정리 | 다섯 차례 실행에서 기록한 17개 인스턴스의 메인 PID와 launch 디렉터리 잔존 없음. `arg-*.scope` 목록 비어 있음. 검증용 Xvfb만 동일성 확인 후 종료, `/proc` 소멸 확인 |

Chrome의 Portal scope 이동은 Running 확인 이후에도 발생했다. 첫 Stop All의 부분 실패를 숨기거나 자동 성공으로 바꾸지 않고 새 요청으로 해결했다. 이전 실행에서는 첫 요청에 2개 모두 종료된 경우도 확인했다. 항상 첫 요청이 성공한다고 보장하지 않는다.

초기 검증 도구는 숨겨진 Chrome 보조 창을 선택해 자연 종료 확인에 실패했다. 표시 중인 `about:blank` 창을 선택하도록 테스트 보조 코드를 수정한 뒤 자연 종료를 재검증했다. 초기 실패 실행도 Stop·정리를 확인했으며 성공 결과에 포함하지 않았다. 실측 과정에서 발견한 완료 후 잔존 errno 및 Stop 실패 원인 소실은 제품 코드와 회귀 테스트를 수정한 뒤 위 최종 실행 파일로 다시 확인했다.

## 남은 검증과 통합

- Controller–TUI에서 실제 실행·상태·종료 호출 흐름 연결과 인수 검증.
- 별도 리뷰어의 공개 API 및 종료 경로 검토.
- Keep Programs와 저장된 인스턴스 복구는 후속 범위다.

현재 구현은 #21 생명주기 백엔드와 실제 실행 모듈을 조합한 검증까지 포함한다. Controller 연동 담당자가 사용할 API는 준비됐지만, 실제 Controller–TUI 인수 검증을 마치기 전에는 #21 전체 완료로 표시하지 않는다.
