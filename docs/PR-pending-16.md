# Issue #16 그룹별 Monitor 수집·집계 변경 기록

## 관련 Issue

- [#16 그룹별 Monitor 수집·CPU/메모리 집계 구현](https://github.com/sys-arg/arg-ubuntu/issues/16)
- [#9 C11 빌드 기반 및 모듈 인터페이스 확정](https://github.com/sys-arg/arg-ubuntu/issues/9)은 완료 상태로 닫혔다.
- [#21 담당자와 합의한 scope 귀속, Monitor API 및 테스트 빌드 규칙](https://github.com/sys-arg/arg-ubuntu/issues/16#issuecomment-7271048360)

## 구현한 기능

### CPU 사용률과 CPU Share

- 동작 — 첫 호출에서 샘플을 수집하고 이후 호출은 기본 1초 간격으로 수집한다. 간격 내 재호출은 `ARG_BUSY`를 반환하며 직전 결과와 baseline을 유지한다. 실제 경과 시간으로 그룹 CPU 사용률을 계산하므로 멀티코어에서 100%를 초과할 수 있다. CPU Share는 같은 구간의 두 그룹 CPU delta로 계산한다. delta 합이 0이면 Share는 Idle 상태다.
- 사용 기술 — `clock_gettime(CLOCK_MONOTONIC)`으로 경과 시간을 구하고, cgroup v2의 `cpu.stat`에서 `usage_usec` 카운터를 읽는다.
- 핵심 코드 — [src/monitor.c](../src/monitor.c)의 `arg_monitor_sample()`, `arg_monitor_poll_at()`, `finish_groups()`, [src/metrics.c](../src/metrics.c)의 `arg_metrics_read_cpu()`

### 메모리와 그룹 상태 집계

- 동작 — 소유권과 점유가 확인된 활성 scope의 메모리를 합산해 MiB로 변환한다. 동일 경로는 한 번만 읽고, 관리 scope에 포함된 하위 cgroup과 상위 slice 전체의 사용량은 별도로 더하지 않는다. 종료 및 Stopping 인스턴스는 집계에서 제외한다.
- 동작 — `running`은 메인 PID의 소속이 확인된 활성 인스턴스 수다. `monitored`는 소유권과 점유가 확인되고 CPU 또는 메모리 카운터를 하나 이상 읽은 고유 scope 수다. 메인 PID가 Unknown이어도 유효한 scope 통계를 집계한다.
- 동작 — Agent와 App의 활성 scope에 동일 경로나 부모·자식 경로가 있으면 입력 순서와 관계없이 양쪽 CPU, 메모리, CPU Share를 Unavailable로 게시한다. 이 샘플은 확인된 `running`을 집계하고 자원 카운터 읽기를 건너뛴다. All Groups의 표시 계약은 양쪽 결과를 참조하는 [#19 화면](https://github.com/sys-arg/arg-ubuntu/issues/19)에서 연결한다.
- 사용 기술 — 읽기 전용 `ArgScopeSnapshot`을 바탕으로 `openat()`으로 scope 디렉터리의 `memory.current`와 `cpu.stat`을 읽는다.
- 핵심 코드 — [src/monitor.c](../src/monitor.c)의 `cross_group_conflict()`, `arg_monitor_sample_at()`, `covered_scope()`, [src/metrics.c](../src/metrics.c)의 `arg_metrics_read_memory()`

### Baseline과 측정 상태

- 동작 — 인스턴스 ID, 그룹, cgroup 경로, `scope_generation`이 일치하는 직전 CPU 샘플을 사용한다. 첫 샘플, scope 재생성, 카운터 감소, 0 이하의 경과 시간, CPU 읽기 실패에서 복구한 첫 샘플은 baseline을 다시 설정한다.
- 동작 — 교차 그룹 충돌 시 양쪽 baseline을 폐기한다. 해소 후 첫 읽기에서 메모리를 표시하고 CPU baseline을 다시 잡는다. 다음 유효 샘플부터 CPU와 Share를 계산한다. 동일 경로에서 새 세대는 baseline을 다시 잡고, 일시적인 PID 미확인은 세대와 baseline을 유지한다.
- 동작 — 빈 그룹은 CPU와 메모리가 0이다. baseline이 필요한 CPU는 Sampling, 읽을 수 없는 값은 Unavailable로 표시한다. 그룹 측정값은 해당 그룹의 모든 집계 대상 값이 준비된 경우 제공하며, CPU Share에는 두 그룹의 유효한 CPU delta가 필요하다.
- 사용 기술 — baseline에 인스턴스 ID와 세대를 값으로 저장하고, cgroup 경로는 Monitor가 관리하는 복사본을 사용한다.
- 핵심 코드 — [src/monitor.c](../src/monitor.c)의 `find_baseline()`, `sample_cpu()`, `arg_monitor_sample_at()`

## 주요 변경 사항

- [src/monitor.c](../src/monitor.c)와 [src/metrics.c](../src/metrics.c)에 샘플링, 카운터 읽기와 집계 구현을 추가했다.
- [include/monitor.h](../include/monitor.h)에 생성·해제·샘플링·조회 계약을 명시했다. Controller가 객체를 소유하고 메인 스레드에서 샘플을 요청한다. 스냅샷의 필드와 샘플 함수 시그니처를 유지한다.
- [include/monitor_internal.h](../include/monitor_internal.h)로 명시적 시각과 임시 cgroup 루트를 지정하는 테스트 진입점을 제공한다. [include/metrics.h](../include/metrics.h)는 카운터 읽기와 계산 함수의 선언을 제공한다.
- [tests/test_arg_metrics.c](../tests/test_arg_metrics.c), [tests/test_monitor.c](../tests/test_monitor.c)에 결정적 샘플과 스냅샷 fixture 검사를 추가했다. [tests/Makefile](../tests/Makefile)은 자동 등록 방식을 유지하며 Monitor 테스트 대상과 전용 객체 두 개에만 새 규칙을 적용한다.

## 검증 결과

- 환경 — WSL2 Ubuntu 24.04.4 LTS 일반 사용자, Linux 6.18.58.1, cgroup v2. 저장소 루트의 `feature/16-group-monitor`에서 실행했다.
- GitHub의 `dev`와 로컬 `origin/dev`가 `0ab15f62203a11844a996b6c3fa7e9af6e24633f`로 일치했다. 작업 트리가 깨끗하고 원격에 작업 브랜치가 없음을 확인한 뒤 `git rebase origin/dev`를 실행했다. 충돌 없이 기능 커밋이 `8296f87932604b7ecc55211d6f0a5768cf1b68b4`로 다시 적용됐다.
- Rebase 직후 아래 명령은 모두 종료 코드 0을 반환했다. 제품 빌드와 테스트 빌드는 경고 없이 완료됐다. C 테스트 실행 파일 6개와 PTY 테스트 6개가 통과했다. 도움말은 `Usage: arg [--help]`를 출력했다.

```sh
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make -f tests/Makefile clean
make clean
make
make -f tests/Makefile test
./arg --help
git diff --check
git diff --check origin/dev
```

- fixture에서 1.5초 구간의 CPU 200%, Share 75%와 25%, 0 분모의 Idle, 메모리 합산 2 MiB, 동일 scope·하위 그룹 중복 제거를 확인했다.
- PID가 Unknown인 사례에서 `0 running / 2 monitored`와 유효한 CPU·메모리 수치가 함께 유지됨을 확인했다. 새 scope, 종료·Stopping scope, scope 세대 및 ID·경로 변경, 카운터 감소, 동일·역행 시각, 읽기 실패와 복구, 빈 그룹·Sampling·Unavailable 구분을 확인했다.
- 교차 그룹 동일 경로와 부모·자식 경로 각각에서 입력 순서를 뒤집어 양쪽 그룹의 CPU·메모리·Share가 모두 Unavailable임을 확인했다. 해소 직후 메모리 1.5 MiB·2 MiB와 CPU·Share Sampling, 다음 샘플에서 CPU 150%·50%와 Share 75%·25%를 확인했다.
- 동일 경로의 세대 변경 직후 Sampling과 다음 CPU 50%, PID 확인이 일시적으로 실패한 샘플에서 CPU 100%와 `0 running / 1 monitored`를 확인했다. CPU 또는 메모리만 읽기 실패한 경우 다른 측정값을 유지했고, `ARG_BUSY` 재호출이 결과와 다음 샘플의 baseline·경과 시간에 영향을 주지 않음을 확인했다.
- 통합 후 #16 본문과 합의 댓글을 다시 조회하고 `origin/dev` 기준 최종 변경 범위를 대조했다. `git range-diff`에서 기능 패치가 동일함을 확인했다. 공용 테스트 자동 등록을 유지하며 Monitor 테스트 의존성만 추가했고, 루트 `Makefile`과 공용 타입의 diff는 비어 있었다.
- 미검증 — 실제 systemd scope 라이프사이클과 Monitor의 연결, 실측 카운터의 종단 간 확인, All Groups 렌더링은 후속 범위다. 현재 세션의 `systemctl --user is-system-running`은 `Failed to connect to bus: Operation not permitted`를 반환했다.
