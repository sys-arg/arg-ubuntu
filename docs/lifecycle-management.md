# 실행 인스턴스 생명주기 관리

## 작업 범위와 선행 상태

- 담당 [Issue #21](https://github.com/sys-arg/arg-ubuntu/issues/21)의 최신 본문과 [최소 생명주기 연동 제안](https://github.com/sys-arg/arg-ubuntu/issues/21#issuecomment-7375986872)을 기준으로 구현한다.
- 필수 선행 #10·#11은 GitHub에서 Closed·Completed 상태를 확인했다. 시작 기준은 `dev`의 `5a534bdbfa60bbd25b14bd7f391973a0f56d5173`이다.
- [Issue #37의 합의](https://github.com/sys-arg/arg-ubuntu/issues/37#issuecomment-7302107570)와 적용된 [공용 상태](../include/arg_types.h), [Controller View](../include/controller_view.h), [Monitor 입력](../include/monitor.h)을 유지한다.
- #17·#20은 병렬 연동 대상이다. 아직 dev에 없는 실행 구현을 이 브랜치에 복사하지 않는다. [PR #50](https://github.com/sys-arg/arg-ubuntu/pull/50)의 #17 헤더와 [PR #52](https://github.com/sys-arg/arg-ubuntu/pull/52)의 #20 구현을 별도 통합 디렉터리에서 조합해 검증한다.
- Keep Programs, 저장된 인스턴스 복원과 재실행 복구는 MVP 이후 범위다. 현재 메모리상의 인스턴스를 관리하며 복구 성공을 게시하지 않는다.

## 소유권과 호출 방식

[lifecycle_manager.h](../include/lifecycle_manager.h)의 `ArgLifecycleSource`는 실행 소유자의 최신 인스턴스 레코드를 값으로 복사한다. PID·경로를 사용자 입력으로 등록하는 인터페이스가 아니다.

기존 Controller의 단일 백엔드 워커가 Registry, Cgroup Manager, Resource Controller, Process Manager 및 Lifecycle Manager를 직렬로 사용한다. 별도 스레드나 D-Bus Manager를 만들지 않는다. 직접 자식의 `waitpid()`는 #17의 `arg_process_poll()`만 담당한다. Lifecycle Manager는 pidfd로 실제 메인 종료를 관찰하며 자식을 회수하거나 PID에 신호를 보내지 않는다.

[lifecycle_process_adapter.h](../include/lifecycle_process_adapter.h)는 #17의 `ArgProcessInfo`를 복사하는 선택 연동 헤더다. 사용하려면 PR #50의 `process_manager.h`·`session_manager.h`가 필요하다. 기본 dev 제품은 이 어댑터를 포함하지 않고도 빌드된다.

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
- `stop_pending` 동안 재전송하지 않는다. 10초 동안 완료를 확인하지 못하면 실패·불확실 상태로 남기고 명시적인 새 요청에서 재검증한다. 기존 systemd job을 취소하거나 종료 성공으로 간주하지 않는다.
- Stop 사전 검증 실패와 오류 원인은 이후 상태 조회가 회복돼도 보존한다. 실제 종료가 확인되거나 새 Stop 요청이 수락된 뒤 해제한다.
- Stop All은 현재 레코드에서 종료와 정리가 확인된 항목만 제외하고 대상을 다시 구성한다. 안전한 대상부터 처리하며 미확인·실패 대상이 하나라도 남으면 전체 성공을 게시하지 않는다.
- Stop All 결과는 해당 요청의 결과다. Controller가 요청 ID와 연결하고, 이후 새 실행이 있었다면 다음 Exit에서 새 Stop All을 요청해야 한다. 진행 중에는 새 Run을 수락하지 않는다.

## 종료 확인과 상태 의미

`termination_confirmed`는 다음 조건을 함께 확인한 뒤 게시한다.

1. 확인한 메인 pidfd의 종료 상태. 메인 PID가 확정되기 전에 실패한 실행은 실행 소유자의 실패·직접 자식 회수 사실을 함께 사용한다.
2. 해당 직접 자식의 회수.
3. 원래 ARG scope의 커널 점유와 PID 목록이 비었거나 디렉터리가 제거됨.
4. Unit이 비활성이거나 제거됨. 제거는 명시적인 D-Bus `GetUnit`의 `NoSuchUnit` 응답으로 확인한다.

커널 디렉터리 조회 실패를 Unit 제거로 해석하지 않는다. 조회 오류, 바뀐 PID/start time, 교체된 Unit, 확인되지 않은 이탈은 Unknown으로 남는다. 원래 인스턴스의 Unit을 다른 Unit으로 자동 대체하지 않는다.

자연 종료, 실패 종료, 종료 진행, 정리 실패를 기존 Exited·Failed·Stopping·Cleanup Failed로 구분한다. PID 확인만 실패했을 때 기존 scope 세대를 유지하며, 소유·점유가 확인된 scope의 통계는 계속 제공한다. 불확실한 후보는 Monitor에서 Unavailable이 되도록 전달하고 외부·교체 Unit은 제외한다.

## 프로필과 자원 정리

[state_manager.c](../src/state_manager.c)는 #17이 만든 `arg/launch-<인스턴스ID>/profile`만 다룬다. 실행 레코드가 살아 있을 때 사용자 소유의 비공개 디렉터리를 파일 디스크립터로 고정한다.

종료가 확인된 뒤에도 같은 UID 프로세스의 명령행에서 프로필 사용 여부를 확인한다. 조회가 불가능하거나 사용 중이면 삭제하지 않고 Cleanup Failed를 게시한다. 삭제는 디렉터리 FD를 기준으로 수행하며 심볼릭 링크를 따라가거나 다른 파일시스템을 순회하지 않는다. 경로가 교체됐으면 삭제를 거부한다. 일반 Chrome 프로필·사용자 문서·외부 프로세스는 대상이 아니다.

프로필 정리가 끝나면 #17의 기존 session 해제가 빈 launch 디렉터리를 정리한다. Lifecycle Manager와 Process Manager의 정리가 완료되기 전에는 Controller 잠금을 해제하거나 종료 성공을 게시하면 안 된다.

## 현재 검증

Ubuntu 24.04 ARM64 컨테이너의 일반 사용자, GCC 13에서 C11·`-Wall -Wextra -Werror`로 제품 빌드와 C 테스트 실행 파일 14개·PTY 테스트 24개를 확인했다. 관련 구현 변경 후 해당 C 테스트를 다시 실행했다.

- 실제 `fork`·pidfd와 지정된 소유자의 `waitpid`를 사용해 자연 종료, 선택 Stop, Stop All 실패·재시도, 중복 요청, 회수 전 좀비 상태, 외부 자식 보호와 메모리 할당 실패를 확인했다.
- D-Bus fixture와 테스트용 cgroup 파일로 Unit 상태·InvocationID·커널 점유·조회 권한·타임아웃을 대조했다. 실제 커널 오류를 주입한 결과로 간주하지 않는다.
- 프로필 사용 중 삭제 거부, 경로 교체 거부와 외부 파일을 가리키는 심볼릭 링크의 안전한 정리를 확인했다.
- Lifecycle·State Manager의 ASan·UBSan·누수 검사와 Lifecycle·State·수정 Cgroup Manager의 GCC `-fanalyzer -Werror` 검사를 수행했다.
- PR #50 고정 헤더에 대한 Process Manager 어댑터의 컴파일 호환성을 확인했다. 이 검사는 실제 제품 통합 성공을 의미하지 않는다.

실제 VM용 선택 검증 도구는 [verify_lifecycle.c](../tests/verify_lifecycle.c)다. GUI 자연 종료에는 자기 부모 검증기가 실행한 Chrome PID/start time·UID·프로필·창 소유자를 다시 확인하고 `WM_DELETE_WINDOW`를 보내는 테스트 전용 보조 코드를 실행 파일에 포함한다. 제품 코드에서 해당 동작을 사용하지 않는다.

컨테이너의 저장소 루트에서 다음 명령을 실행했다. 실제 User Manager·GUI 실측과 구분한다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean
make CFLAGS='-std=c11 -Wall -Wextra -Werror'
make -f tests/Makefile clean
make -f tests/Makefile test CFLAGS='-std=c11 -Wall -Wextra -Werror'
```

## Ubuntu VM 실제 종료 검증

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
