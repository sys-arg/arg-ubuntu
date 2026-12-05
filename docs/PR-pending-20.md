# Chrome MVP scope 재편입 구현 변경 기록

## 관련 Issue

- [Issue #20](https://github.com/sys-arg/arg-ubuntu/issues/20): Chrome·VS Code Portal scope 이탈 감지와 재편입.
- [Issue #46](https://github.com/sys-arg/arg-ubuntu/issues/46): 발표 대상 App의 실제 이탈 대응을 우선하는 MVP 범위.
- 필수 선행 [Issue #10](https://github.com/sys-arg/arg-ubuntu/issues/10)은 Closed·Completed 상태를 확인했다.
- 실제 실행 검증에는 [PR #50](https://github.com/sys-arg/arg-ubuntu/pull/50)의 #17 코드를 별도 통합 디렉터리에서 사용했다. 이 PR에 #17 코드를 포함하지 않는다.

## 구현한 기능

### 확인한 Chrome 인스턴스의 이탈 판정

- 동작 — tracker의 최신 ID·상태·scope 세대와 PID/start time, native 실행 파일, UID 및 Unit 소유권·동일성을 확인한다. 이번 MVP는 회수하지 않은 직접 자식인 Chrome native main PID를 지원한다.
- 사용 기술 — Linux `/proc`, `pidfd_open()`·`poll()`과 기존 Cgroup Manager의 `sd-bus` 조회로 프로세스 및 Unit을 대조한다. tracker는 같은 직렬 작업자에서 메모리 조회만 수행한다.
- 핵심 코드 — `src/app_scope.c`의 `arg_app_scope_reconcile()`, `as_guard()` 및 `include/app_scope.h`의 tracker·report 계약.

### 단일 PID 재편입과 실제 소속 확인

- 동작 — 같은 User Manager의 확인된 Chrome desktop scope에서 원래 ARG 소유 scope로 해당 PID만 이동한다. 이미 편입돼 있으면 전송하지 않는다. 실제 소속이 확인돼야 Running을 반환하고, 실패·불확실 상태는 Unknown과 단계별 오류로 전달한다.
- 사용 기술 — 목적지 디렉터리를 고정한 파일 디스크립터와 `cgroup.procs`의 단일 `write()`를 사용한다. 기존 일반 사용자 권한만 사용하며 위임·권한 변경이나 외부 Unit의 속성 변경·Stop 요청은 없다. 이동 후 Unit, `/proc/<pid>/cgroup`, `cgroup.procs` 및 `cgroup.events`를 재조회한다.
- 핵심 코드 — `src/cgroup_manager.c`의 비공개 `arg_cgroup_attach_one()`, `src/app_scope.c`의 `as_verify()`.

## 주요 변경 사항

- `include/app_scope.h`, `src/app_scope.c`: tracker 입력, 소유권·동일성 검사, 이동과 실제 소속 확인 및 결과 API.
- `src/cgroup_manager.c`, `src/cgroup_manager_internal.h`: 기존 Manager를 공유하는 비공개 이동 함수. #10 공개 API를 유지한다.
- `tests/test_app_scope.c`, `tests/test_cgroup_manager.c`, `tests/Makefile`: 정상·불확실·오류 동작과 단일 쓰기 검증.
- `tests/verify_app_scope.c`: #17 소스가 있는 별도 통합 디렉터리용 선택 실행 도구. 자동 테스트에 포함하지 않는다.
- [상세 검증 기록](app-scope-verification.md): 환경, 실제 로그 요약, 실행 파일 해시, 정리 및 남은 범위.
- 최신 `dev`의 `5a534bdbfa60bbd25b14bd7f391973a0f56d5173`을 병합했다. 내부 헤더 충돌은 두 기능의 선언을 보존해 해결했으며 dev의 Controller 구현은 PR 변경 범위에 포함하지 않는다.

## 검증 결과

- Ubuntu 24.04.5 ARM64 컨테이너, GCC 13, 일반 사용자에서 의존성을 확인하고 `make clean`, `make CFLAGS='-std=c11 -Wall -Wextra -Werror'`, `make -f tests/Makefile test CFLAGS='-std=c11 -Wall -Wextra -Werror'`를 실행했다.
- 최신 dev 병합 후보의 제품 빌드, C 테스트 실행 파일 13개·PTY 테스트 24개, App scope의 ASan·UBSan·누수 검사와 App scope·Cgroup Manager의 `-fanalyzer -Werror` 검사가 통과했다. 구체적인 분석 명령은 상세 검증 기록에 있다.
- 최초 dev 기준과 #17의 `3754bd5fd4e808efca04fa3c6aebf430286f26d6`을 조합한 별도 환경에서도 제품 빌드·C 13개·PTY 24개를 확인했다.
- Ubuntu 24.04.4 ARM64 VM, systemd 255, cgroup v2, 공식 Chrome, 인증된 Xvfb의 일반 사용자 세션에서 실제 이탈·재편입을 2회 확인했다. 요청 수락과 커널 소속, 15초 Running 유지, 추가 전송 없는 재확인 및 자식 회수를 확인했다.
- `systemctl --user show`와 `/proc`의 경로 일치, 메인 PID의 `cgroup.procs` 포함, 자원 집계 및 GUI `IsViewable` 상태를 확인했다. 생성한 Chrome·가상 화면과 승인된 미사용 검증 프로필을 정리했다.
- `git diff --check`와 최신 Issue 정상·오류 동작 및 PR 전체 변경 범위의 2차 대조를 마쳤다.

## 미구현·미검증 범위

- Chrome MVP의 부분 구현이다. VS Code와 다른 실행 환경, 직접 자식이 아닌 PID, 반복 재시도 및 다양한 Portal 환경은 후속 범위로 남긴다. #20은 전체 완료로 닫지 않는다.
- 실제 Controller–TUI·생명주기 모듈의 tracker 어댑터와 호출 흐름은 후속 통합 대상이다. 실행 도구의 결과를 전체 제품 성공으로 간주하지 않는다.
- 최신 dev 병합 후 VM 실측은 재실행하지 않았다. VM 결과의 코드 조합과 실행 파일 해시는 상세 기록에 고정했다. 시스템 호출 오류 주입 결과는 실제 커널 오류 실측과 구분한다.
- 통합된 제품의 성능 비교는 #24 범위이며 이번 자원 집계 확인을 성능 결과로 사용하지 않는다.
