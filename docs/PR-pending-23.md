# PR 예정 · 발표용 MVP 인수 테스트 사전 준비

## 관련 Issue

- [#23 Ubuntu·WSLg 기능 인수 테스트와 회귀 검증](https://github.com/sys-arg/arg-ubuntu/issues/23) · 필수 선행 [#19 기능별 TUI 화면](https://github.com/sys-arg/arg-ubuntu/issues/19)은 완료로 닫혔다.
- [#22 Controller 통합](https://github.com/sys-arg/arg-ubuntu/issues/22) · [#24 성능 평가](https://github.com/sys-arg/arg-ubuntu/issues/24) · [#45 검증 범위](https://github.com/sys-arg/arg-ubuntu/issues/45) · [#46 MVP 개발 방향](https://github.com/sys-arg/arg-ubuntu/issues/46)
- [PR #47 공통 개발 규칙](https://github.com/sys-arg/arg-ubuntu/pull/47)과 [PR #48 Controller 1차 통합](https://github.com/sys-arg/arg-ubuntu/pull/48)은 조회 시점에 열려 있었다.

## 구현한 기능

### 일반 사용자 환경 점검

- 동작 — Ubuntu·WSL2·GUI 세션 정보, 빌드 의존성, User Manager와 CPU controller, 기존 ARG 이름의 Unit·프로세스와 잠금, 프로그램 PATH 후보와 CPU affinity를 확인한다. 누락 항목에는 후속 검증에 미치는 영향을 표시한다.
- 사용 기술 — Bash, `pkg-config`, `findmnt`, `systemctl --user`, `/proc/locks`, `pgrep` 및 `/proc` CPU 정보를 읽는다.
- 핵심 코드 — `tests/integration/check_environment.sh`의 `block()`, User Manager 및 Controller 잠금 관측부.

### 실제 상태 증거 수집

- 동작 — 시각과 SHA, Unit 상태 및 실제 `ControlGroup`, slice `cpu.weight`, slice·scope의 자원 카운터와 점유, 지정한 PID의 소속 및 start time을 수집한다. 조회 실패와 빈 인벤토리를 명시한다.
- 사용 기술 — `systemctl --user show` 속성과 발견한 cgroup v2 마운트로 커널 파일을 읽는다. `/proc/PID/stat`의 start time을 소속 조회 전후에 대조한다.
- 핵심 코드 — `tests/integration/collect_evidence.sh`의 `collect_unit()`, `collect_pid()`.

### 발표용 인수 절차와 기록

- 동작 — #23의 10개 테스트에 전제 조건, 절차, 관측값, 성공 기준과 결과 기록 위치를 제공한다.
- 사용 기술 — #10 cgroup 규칙, #14 정책 변환, #16 Monitor 및 #37 Controller–TUI 공개 필드를 기준으로 실제 관측값과 제품 표시를 대조하는 절차를 기록한다.
- 핵심 문서 — [인수 테스트](acceptance-tests.md)의 BUILD부터 DEMO까지와 결과 기록 양식.

## 주요 변경 사항

- [check_environment.sh](../tests/integration/check_environment.sh)와 [collect_evidence.sh](../tests/integration/collect_evidence.sh)를 실행 가능한 개발 검증 도구로 추가했다.
- [acceptance-tests.md](acceptance-tests.md)에 현재 체크아웃, PR #48 병합 후, Registry·실행·생명주기 연동 후의 검증 조건을 기록했다.

## 검증 결과

WSL2 Ubuntu 24.04.4 LTS 일반 사용자, Linux `6.18.58.1-microsoft-standard-WSL2`, x86_64, GCC 13.3, GNU Make 4.3, pkg-config 1.8.1, systemd 255, cgroup v2에서 확인했다. 브랜치는 `test/23-mvp-acceptance`, 기준 HEAD와 `origin/dev`는 `bbe4348cddeb0be5ff21c009fdbb8afee6e8fd96`이다.

저장소 루트에서 아래 명령을 실행했다. `test_pid`는 추적 검증에서 전용으로 실행한 짧은 `sleep` 프로세스의 PID였다.

```bash
bash -n tests/integration/check_environment.sh
bash -n tests/integration/collect_evidence.sh
tests/integration/check_environment.sh
tests/integration/collect_evidence.sh --external-pid "$test_pid"
tests/integration/collect_evidence.sh --unit arg-acceptance-missing.scope --pid 2147483647
tests/integration/collect_evidence.sh --pid 0
tests/integration/collect_evidence.sh --unit '*.scope'
git diff --check
```

- 실제 일반 사용자 세션에서 환경 점검 `0`을 확인했다. 빌드 라이브러리 6종, User Manager의 CPU controller, DISPLAY·WAYLAND_DISPLAY 설정 및 xterm·지원 프로그램 PATH 후보가 확인됐다. CPU affinity와 온라인 CPU는 `0-15`였다. 샌드박스 안에서는 User Manager 연결이 `Operation not permitted`였고, 도구가 환경 제약을 표시했다.
- 실제 수집은 ARG 이름의 Unit 0개 및 `sleep` PID의 `0::/non-systemd`와 start time을 출력하고 `0`을 반환했다. 없는 Unit 및 PID는 각 `UNAVAILABLE`과 `1`, 잘못된 인자는 `2`를 반환했다.
- WSL2에서 `strace -f -e trace=%file,flock`으로 두 도구를 확인했다. 전후 ARG Unit 목록, 기존 잠금 파일 메타데이터, 검증용 상태 파일이 동일했다. 일반 파일 쓰기와 잠금 획득 시도는 관측되지 않았다.
- 임시 모의 입력으로 기본 slice 3개, 명시한 scope, `cpu.weight`, `cpu.stat`, `memory.current`, `cgroup.events`, 빈 `cgroup.procs` 수집을 확인했다. 잘못된 cgroup 경로, ARG 계층 밖 scope, 누락된 카운터의 오류 표시도 확인했다.
- 최신 #23 본문과 #19 완료 상태를 다시 확인했다. `origin/dev` 기준 변경 범위 및 문서의 10개 테스트 항목을 대조하고 `git diff --check`와 미추적 파일 공백 검사를 수행했다.
- 미수행 — 제품 클린 빌드, C·PTY 전체 회귀, 실제 `./arg` 실행 및 GUI 표시, 관리 scope의 커널 가중치·Monitor·종료 실측, #24 성능 측정. 이번 변경은 도구와 절차에 한정한다. 실제 관리 scope는 이번 환경 조회에서 관측되지 않았고 PR #48의 기존 실측은 해당 PR의 기록에 남아 있다. 제품 확인은 [인수 테스트](acceptance-tests.md)의 단계별 조건에 따라 수행한다.
