# 생명주기 백엔드와 안전한 선택·전체 종료 구현

## 관련 Issue

- [Issue #21](https://github.com/sys-arg/arg-ubuntu/issues/21): 생명주기 백엔드 MVP 부분 구현. Controller–TUI 연결과 인수 검증이 남아 있으므로 이 PR로 Issue를 닫지 않는다.
- [최소 연동 계약](https://github.com/sys-arg/arg-ubuntu/issues/21#issuecomment-7375986872), [Issue #37 종료 계약](https://github.com/sys-arg/arg-ubuntu/issues/37#issuecomment-7302107570), [Issue #46 MVP 범위](https://github.com/sys-arg/arg-ubuntu/issues/46).
- 필수 선행 #10·#11의 Closed·Completed 상태를 제출 전 다시 확인했다.
- 기준 `dev`: `5a534bdbfa60bbd25b14bd7f391973a0f56d5173`.

## 구현한 기능

### 인스턴스 추적과 종료 확인

- 동작 — 실행 소유자가 제공한 인스턴스 ID·메인 PID·scope·상태를 복사하고, 종료 요청 수락·진행·완료·정리 완료를 구분한다. 메인 종료, 직접 자식 회수, 원래 Unit 비활성/제거 및 커널 scope 점유 해제를 함께 확인한다.
- 사용 기술 — `/proc`의 PID/start time·UID·cgroup 대조, `pidfd_open`·`poll`의 메인 종료 관찰, 기존 `sd-bus`·Cgroup Manager의 조회를 사용한다. 직접 자식의 `waitpid` 소유자는 #17 하나로 유지한다.
- 핵심 코드 — [lifecycle_manager.c](../src/lifecycle_manager.c)의 `arg_lifecycle_poll()`·`lm_refresh()`, [cgroup_manager.c](../src/cgroup_manager.c)의 `arg_cgroup_confirm_scope_end()`.

### 선택 Stop과 Stop All

- 동작 — 최신 등록 대상의 소유권·동일성을 재검증하고 기존 scope Stop을 요청한다. 조회 오류나 부분 실패를 성공으로 표시하지 않으며, 진행 중 중복 전송을 막고 관찰 기한 이후 명시적인 새 요청을 허용한다. 실패한 Stop의 원인은 단순 상태 회복으로 지워지지 않는다.
- 사용 기술 — 기존 `arg_cgroup_stop()`의 소유권 확인과 systemd User Manager 제어를 재사용하고 `CLOCK_MONOTONIC`으로 완료 관찰 기한을 관리한다.
- 핵심 코드 — [lifecycle_manager.c](../src/lifecycle_manager.c)의 `lm_stop_one()`·`arg_lifecycle_stop()`·`arg_lifecycle_stop_all()`·`lm_publish()`.

### Monitor 입력과 연동 API

- 동작 — 기존 `ArgScopeSnapshot`으로 최신 상태·메인 PID 확인·소유/점유·scope generation을 제공하고 확인된 종료 항목을 제외한다. 인스턴스 조회에는 종료 기록도 남기므로 Controller의 활성 목록은 `termination_confirmed`로 제외해야 한다.
- 사용 기술 — 기존 Monitor 타입을 유지한다. 선택 어댑터가 #17의 `ArgProcessInfo`를 값으로 복사하며, 작업은 기존 Controller 백엔드 워커에서 직렬 호출하도록 계약한다. 별도 스레드나 D-Bus Manager를 만들지 않는다.
- 핵심 코드 — [lifecycle_manager.h](../include/lifecycle_manager.h), [lifecycle_process_adapter.h](../include/lifecycle_process_adapter.h), `arg_lifecycle_scopes()`.

### 인스턴스 전용 임시 프로필 정리

- 동작 — #17이 만든 인스턴스 전용 프로필만 종료 확인 후 정리한다. 사용 중이거나 경로가 교체됐거나 조회가 불가능하면 정리를 거부한다. 일반 사용자 프로필과 외부 파일을 보호한다.
- 사용 기술 — 디렉터리 FD 고정, `openat`·`fstatat`·`unlinkat`과 `O_NOFOLLOW`, 동일 UID 프로세스의 `/proc` 사용 여부 조회를 사용한다.
- 핵심 코드 — [state_manager.c](../src/state_manager.c)의 `arg_state_profile_pin()`·`arg_state_profile_cleanup()`.

## 주요 변경 사항

- `include/lifecycle_manager.h`, `src/lifecycle_manager.c`: 상태 조회, 선택/전체 종료, Monitor 스냅샷.
- `include/lifecycle_process_adapter.h`: #17 헤더가 준비된 통합 트리에서 선택적으로 사용하는 어댑터. 기본 dev 빌드에 #17 의존성을 강제하지 않는다.
- `include/state_manager.h`, `src/state_manager.c`: 인스턴스 전용 프로필 정리.
- `src/cgroup_manager.c`, `src/cgroup_manager_internal.h`: 읽기 전용 종료 확인 보조 함수. 공개 Cgroup API와 기존 제어 동작은 유지한다.
- `tests/test_lifecycle_manager.c`, `tests/test_state_manager.c`, `tests/test_cgroup_manager.c`, `tests/Makefile`: 관련 단위·fixture 테스트와 선택 통합 검증 빌드.
- `tests/verify_lifecycle.c`, `tests/integration/close_lifecycle_window.py`: 실제 #17·#20 결합용 검증 도구. 자동 테스트에서는 실행하지 않는다.
- [생명주기 연동 및 실측 기록](lifecycle-management.md): API 수명, 워커/회수 책임, 실제 결과와 남은 통합 범위.
- 새 제품 라이브러리 의존성은 없다. 실제 검증 도구에는 기존 VM의 Python 3·libX11·xwininfo·xterm·Xvfb 및 공식 Chrome·Codex를 사용했다. 루트 Makefile, main.c, Controller와 공용 상태 타입은 수정하지 않았다.

## 검증 결과

호스트는 macOS이며 빌드와 자동 테스트는 Ubuntu 24.04 ARM64 컨테이너의 일반 사용자·GCC 13에서 실행했다. 최종 코드로 제품 빌드, C 테스트 실행 파일 14개, PTY 테스트 24개 및 `./arg --help`를 통과했다.

```bash
# Ubuntu 검증 디렉터리의 저장소 루트
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean
make CFLAGS='-std=c11 -Wall -Wextra -Werror'
make -f tests/Makefile clean
make -f tests/Makefile test CFLAGS='-std=c11 -Wall -Wextra -Werror'
./arg --help
```

- Lifecycle·State Manager의 ASan·UBSan·누수 검사 및 관련 Cgroup Manager를 포함한 GCC `-fanalyzer -Werror` 검사를 통과했다.
- 단위 테스트에서 자연 종료·직접 자식 회수·회수 전 좀비·외부 자식 보호, 선택 Stop·Stop All 부분 실패/재요청·중복 요청·관찰 기한·실패 원인 유지, Unknown scope 통계·generation 유지·스냅샷 할당 실패를 확인했다.
- D-Bus fixture/테스트 cgroup 파일로 비활성 Unit·점유·교체·권한 거부·타임아웃을 검증했다. 이를 실제 커널 오류 주입 결과로 표시하지 않는다.
- 프로필 사용 중/경로 교체 시 정리 거부, 외부 파일로 향하는 심볼릭 링크 정리 시 외부 파일 보존을 확인했다.
- 2026-12-05~06 KST Ubuntu 24.04.4 ARM64 VM 일반 사용자·systemd 255·cgroup v2·전용 Xvfb에서 실제 Chrome 158.0.8127.107과 Codex 0.174.0을 검증했다. #17 `3754bd5fd4e808efca04fa3c6aebf430286f26d6`, #20 `998071368dd8e9b969afcd1499ec89e4e5c9f988`을 별도 통합 트리에 조합했다. 해당 이슈의 구현은 이 PR에 포함하지 않았다.
- 실제 Chrome 창 닫기 후 자연 종료, Chrome 선택 Stop 후 Codex 유지·Monitor scope 1개, Stop All 완료·자식 회수·Unit/커널 점유 해제·자동 프로필 정리를 확인했다.
- 최종 Stop All 첫 요청은 Chrome scope 이탈로 2개 중 1개만 완료했다. Unknown·`EXDEV`를 유지하고 전체 성공을 거부했다. #20 재편입 후 새 요청에서 남은 1개가 완료됐으며 최종 `FINAL result=0`·종료 코드 0을 확인했다. 초기 도구의 숨겨진 창 선택 실패도 기록에 남기고 수정 후 재검증했다.
- 검증 도구 SHA-256: `4f0d5db1acf49431057edfb3475858826ede09795adbd193053cf287dcdedefd`. 다섯 차례 실행에서 기록한 17개 인스턴스의 메인 PID·launch 디렉터리 잔존 없음, 관리 scope 목록 비어 있음, 검증용 Xvfb 종료를 확인했다.
- 검증 디렉터리와 작업 트리의 최종 소스 해시를 대조했다. `git diff --check`를 통과했다. VM 실행 명령과 상세 결과는 [실측 기록](lifecycle-management.md#ubuntu-vm-실제-종료-검증)을 참조한다.

## 미검증 항목과 남은 범위

- 실제 Controller–TUI 호출 연결과 통합 인수 검증은 #22 연동 후 수행해야 한다. 이 PR은 백엔드 부분 구현이며 #21 전체 완료를 선언하지 않는다.
- 공개 API와 종료 경로에 대한 별도 리뷰어 검토는 이 PR에서 요청한다.
- Keep Programs, 저장된 인스턴스 복원과 재실행 복구는 최신 Issue의 후속 범위이며 구현하지 않았다.
- Controller는 동일 워커에서 모든 호출을 직렬화하고 스냅샷을 복사해야 한다. Stop All 진행 중 새 Run을 막고 결과를 요청 ID에 연결하며, 부분 실패 후에는 새 요청에서 대상을 다시 구성해야 한다.
