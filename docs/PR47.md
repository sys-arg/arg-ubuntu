# 발표용 MVP 개발 및 검증 규칙 정비

## 관련 Issue

- [Issue #46 · 발표용 MVP 우선 개발 및 Issue 의존 관계 재조정](https://github.com/sys-arg/arg-ubuntu/issues/46)
- [Issue #45 · ARG 공통 개발 범위 및 검증 수준 조정](https://github.com/sys-arg/arg-ubuntu/issues/45), [최종 합의 댓글](https://github.com/sys-arg/arg-ubuntu/issues/45#issuecomment-7350317531)

## 구현한 기능

### MVP 착수, 통합 및 완료 기준

- 동작 — 담당 Issue의 필수 선행 이슈는 GitHub의 Closed·Completed 상태를 확인한다. 병렬 개발 대상은 최소 공개 인터페이스를 기준으로 개발과 테스트를 시작하고 실제 연동 조건이 충족된 기능부터 Controller와 TUI에 연결한다. 부분 구현 PR의 병합 시 완료한 범위와 남은 범위를 기록하고, Issue 전체는 해당 완료 조건을 충족하면 닫는다.
- 사용 기술 — GitHub Issue 본문의 `### 필수 선행 이슈`와 `### 병렬 개발 및 통합 조건`을 착수와 연동 판단에 사용한다. 제품 통합에는 최신 유효 Registry 결과와 실제 백엔드 확인 결과를 사용한다.
- 핵심 규칙 — [AGENTS.md](../AGENTS.md)의 작업 기준, 협업과 변경 범위.

### 검증 범위와 성능 측정 기준

- 동작 — MVP 핵심 기능과 유지되는 공개 계약을 중심으로 검증한다. #45에서 합의한 전문적인 실행 파일 보안 분석은 제외하고, 기본 실행 조건, 필수 시스템 호출 오류 처리, 프로세스 소유권, 실제 커널 상태 및 사용자 데이터 보호 검증을 유지한다.
- 사용 기술 — C·PTY 테스트와 실제 systemd·cgroup v2·GUI 통합 검증의 증거를 구분한다. 측정 도구 준비와 독립적인 커널 메커니즘 검증은 제품 통합과 병행하며, 제품 성능은 실제 백엔드 통합과 커널 상태 확인 후 측정한다.
- 핵심 규칙 — [AGENTS.md의 검증과 인수 조건](../AGENTS.md#검증과-인수-조건).

## 주요 변경 사항

- [AGENTS.md](../AGENTS.md)에서 담당 Issue 접근과 필수 선행 이슈 완료 확인에 대한 중단 규칙을 유지하고, 개별 요구사항이나 백엔드의 미비는 영향 범위를 기록한 뒤 독립 작업을 계속할 수 있게 했다.
- 기존의 선행 PR 일괄 분리 규칙을 조정해, 담당자 간에 합의한 공용 계약 변경을 별도 PR 또는 합의된 관련 PR에 반영할 수 있게 했다.
- 의존성 확인, 클린 빌드, 관련 단위 테스트, 전체 회귀 테스트 및 PR 전 2차 검증을 유지했다. sanitizer, 정적 분석 및 독립 리뷰는 변경된 기능과 유지되는 공개 계약을 중심으로 수행한다. 제품 기술 기준과 시스템 변경 및 실행 안전 규칙을 그대로 적용한다.

## 검증 결과

- WSL2 Ubuntu 24.04.4 LTS 일반 사용자 환경에서 `docs/46-mvp-development`의 초기 작업 트리가 깨끗했고, 브랜치의 HEAD와 `origin/dev`가 #46 기준 커밋 `bbe4348cddeb0be5ff21c009fdbb8afee6e8fd96`과 일치함을 확인했다. GitHub 비교 조회에서 원격 `dev`도 같은 커밋임을 확인했다.
- GitHub에서 #45·#46의 본문과 합의 댓글, 관련 이슈 9개의 본문을 직접 조회했다. 수정 후 다시 조회해 최신 요구사항을 수정 전후의 AGENTS.md 전체와 대조했다. 아래 표의 필수 선행 이슈 중 #10·#11·#14·#16·#19·#37·#39는 Closed·Completed 상태이며, #12·#15는 Open 상태다.

| Issue | 필수 선행 이슈 | MVP 착수·통합과 후속 범위 |
| --- | --- | --- |
| [#12](https://github.com/sys-arg/arg-ubuntu/issues/12) | #11, #39 | 발표 대상의 기본 탐색과 최신 Ready를 우선하고 최소 Registry 계약을 조기에 제공한다. 추가 설치 환경과 자동 설치 연동은 후속 범위다. |
| [#15](https://github.com/sys-arg/arg-ubuntu/issues/15) | #12 미완료 | MVP는 사전 설치한 프로그램을 사용한다. 실제 자동 설치·승인·재탐색은 #12 완료 후 후속 개발 범위다. |
| [#17](https://github.com/sys-arg/arg-ubuntu/issues/17) | #10, #14 | #12와 병행해 최소 실행을 개발한다. 실제 제품은 최신 유효 Registry 결과와 실제 cgroup 소속을 확인한다. 다른 프로그램과 환경 지원은 후속 범위다. |
| [#18](https://github.com/sys-arg/arg-ubuntu/issues/18) | #15 미완료 | 발표에 필요한 경우 사전 설치한 공식 Linux Desktop 버전을 사용한다. deb 및 tar.gz 자동 설치는 #15 완료 후 후속 개발 범위다. |
| [#20](https://github.com/sys-arg/arg-ubuntu/issues/20) | #10 | #17과 병행해 이탈 확인을 준비한다. 발표 대상 App이 실제로 이탈해 자원 제어에 영향이 있을 때 재편입을 MVP에 연동하고 나머지 환경은 후속 범위로 둔다. |
| [#21](https://github.com/sys-arg/arg-ubuntu/issues/21) | #10, #11 | #17·#20과 병행해 기본 종료를 구현한다. 실제 검증에는 최소 실행 기능과 필요한 이탈 대응을 사용한다. 재실행 복구는 후속 범위다. |
| [#22](https://github.com/sys-arg/arg-ubuntu/issues/22) | #10, #11, #14, #16, #19, #37 | #12·#17·#20·#21 중 준비된 백엔드부터 연동한다. #15·#18의 자동 설치와 전체 복구 연동은 후속 범위다. |
| [#23](https://github.com/sys-arg/arg-ubuntu/issues/23) | #19 | #22와 병행해 인수 테스트를 준비하고 실제 연동된 기능부터 검증한다. 최종 인수는 실제 통합을 기준으로 하고 설치·복구 전반의 검증은 후속 범위다. |
| [#24](https://github.com/sys-arg/arg-ubuntu/issues/24) | #10, #14 | #22와 병행해 측정 도구와 환경을 준비하고 CPUWeight 메커니즘을 검증한다. 제품 성능 측정은 #22의 MVP 통합과 실제 커널 상태 확인 이후 수행한다. |

- [Issue Ready Notification](../.github/workflows/issue-ready-notification.yml)의 필수 선행 이슈 파서와 완료 판정 함수를 위 9개 이슈 본문 및 조회 상태에 적용했다. 이 CI는 이슈가 Completed로 닫힐 때 `### 필수 선행 이슈` 아래의 `- #번호` 항목을 검사하고, 그 목록이 모두 Closed·Completed인 열린 이슈의 담당자에게 한 번 알린다. 병렬 연동 조건의 충족 여부는 관련 Issue에서 따로 확인한다.
- 저장소 루트에서 다음 명령으로 공백 오류와 변경 범위를 확인했다. 변경 대상은 `AGENTS.md`와 이 기록 두 파일이다.

  ```bash
  git status --short --branch
  git diff --check
  git diff --name-status origin/dev
  git diff origin/dev -- AGENTS.md
  git diff --no-index --check /dev/null docs/PR-pending-46.md
  git diff --no-index /dev/null docs/PR-pending-46.md
  ```

- 문서 변경이므로 제품 의존성 검사, 빌드, C·PTY·회귀 테스트, sanitizer, 정적 분석, 실제 systemd·cgroup v2·GUI 통합 및 성능 실측은 실행하지 않았다. 알림 CI는 코드와 파서 동작을 확인했으며 GitHub Actions 실행은 검증 범위에 포함하지 않았다.
