# PR 번호 대기 · UTM 제출 후보 실제 인수

## 관련 Issue

- [Issue #62](https://github.com/sys-arg/arg-ubuntu/issues/62)의 UTM 실제 실행·자원 제어·종료 인수.
- [Issue #22](https://github.com/sys-arg/arg-ubuntu/issues/22)는 Closed·Completed.
- 검증 SHA `cb4d3b5cac1edb976bb855b390bd2ee177af6de4`에는 PR #58과 #65가 포함된다. 같은 SHA의 클린 빌드·전체 회귀는 [PR #66](https://github.com/sys-arg/arg-ubuntu/pull/66)에 기록돼 있다.

## 구현한 기능

- 동작 — 제출 후보의 콘솔 안내와 연속 X11 실행·종료, 외부 대상 보존을 실제 UTM에서 검증했다.
- 사용 기술 — ncursesw TUI를 UTM 일반 사용자 세션에서 조작했다. 기존 증거 수집기로 systemd User Manager의 Unit 속성, cgroup v2 카운터와 `/proc`의 PID 소속을 대조했다.
- 검증 근거 — [인수 기록](acceptance-tests.md#2026-12-19-utm-제출-후보-실제-인수)과 `tests/integration/check_environment.sh`, `tests/integration/collect_evidence.sh`.

## 주요 변경 사항

- `docs/acceptance-tests.md`에 2026-12-19 UTM 결과, 재현 명령, 조작 순서, 커널과 종료 증거, 미검증 항목을 추가했다.
- 이번 PR의 변경 범위는 인수 문서와 이 변경 기록이다.

## 검증 결과

- Ubuntu 24.04 aarch64, Linux `6.8.0-151-generic`, systemd `255.4-1ubuntu8.19`, Xorg/xterm/Openbox, UID 1000.
- VM에서 `make`가 반환값 0으로 완료됐다. tty1에서 설치 경로·GUI 부재 이유·Run 거절을 확인했다.
- 한 GUI 세션에서 Codex·Chrome 동시 실행, 네 가지 CPU 가중치의 커널 반영, Monitor의 메모리 집계·Resize, Chrome 선택 정지·재실행·창 닫기, 두 프로그램 전체 종료를 확인했다.
- 전체 종료 뒤 실행별 scope·임시 프로필 정리, 터미널 설정 복원과 잠금 재획득을 확인했다. 외부 시험 PID의 start time·cgroup과 canary 해시가 유지됐다.
- `make -sf tests/Makefile tests/.build/test_application_registry`와 테스트 직접 실행 모두 0. 이전 UTM 단언 실패는 이번 실행에서 재현되지 않았으며 원인은 미확정이다.
- App 가중치와 선택 Stop은 첫 요청에서 Busy 후 재시도로 성공했다. 정확히 정렬된 CPU 샘플 수치, 강제 조회 실패, Pending 중 입력과 Resize, Lifecycle 강제 예외는 이번 실제 VM 검증의 미검증 항목이다. 원본 로그는 VM 내부에 보관한다.
- Issue #62 최신 본문과 추가한 전체 diff를 확인했다. `git diff --check` 통과.
