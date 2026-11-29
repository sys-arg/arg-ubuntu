# 제출 검사와 Issue 완료 알림 main 반영

## 관련 Issue

- [#26 C 전용 제출](https://github.com/sys-arg/arg-ubuntu/issues/26)
- [#28 릴리즈에서 개발 테스트 제외](https://github.com/sys-arg/arg-ubuntu/issues/28)
- [#30 선행 Issue 완료 알림](https://github.com/sys-arg/arg-ubuntu/issues/30)

## 구현한 기능

### main 대상 제출 검사

- 동작 — 전체 병합 후보의 C 소스와 허용 파일 유형, Makefile의 Python 참조, 릴리즈 브랜치 형식과 개발 전용 경로를 검사한다. 제품 파일이 있는 후보에는 Ubuntu 24.04에서 클린 빌드와 `./arg --help`도 실행한다.
- 사용 기술 — GitHub Actions, Git 추적 트리, Bash, GNU Make.
- 핵심 경로 — [C 전용 검사](../.github/workflows/main-c-only.yml)와 [릴리즈 제출 검사](../.github/workflows/release-validation.yml).

### 후속 Issue 담당자 알림

- 동작 — 선행 Issue가 완료로 닫히면, 모든 선행 조건이 충족된 후속 Issue의 담당자를 한 번 멘션한다.
- 사용 기술 — GitHub Actions의 Issue 종료 이벤트와 GitHub Issues REST API.
- 핵심 경로 — [Issue 완료 알림](../.github/workflows/issue-ready-notification.yml).

## 주요 변경 사항

- `dev`의 기준 커밋 `56a01a64c8752241e0e343c52bde41c7fad00f9f`에서 [#27](https://github.com/sys-arg/arg-ubuntu/pull/27), [#29](https://github.com/sys-arg/arg-ubuntu/pull/29), [#31](https://github.com/sys-arg/arg-ubuntu/pull/31)의 변경을 가져왔다.
- [AGENTS.md](../AGENTS.md)와 [CONTRIBUTING.md](../CONTRIBUTING.md)의 테스트와 릴리즈 규칙을 반영했다.

## 검증 결과

- 기준 `dev`와 제출 스냅샷의 파일을 비교했고, `tests/`와 개발 전용 워크플로가 제외된 것을 확인했다. `git diff --check`, 워크플로 YAML과 제출 검사 스크립트의 Bash 구문을 확인했다.
- 두 제출 검사 스크립트가 로컬 후보 트리에서 통과했다. 현재 후보에는 제품 소스와 Makefile이 없어 제품 빌드 및 실행 단계가 생략된다.
- 자동 알림의 실제 동작은 워크플로가 `main`에 반영된 뒤 새 Issue 완료 이벤트에서 확인한다.
