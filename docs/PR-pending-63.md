# PR 번호 대기 · 제출용 README와 문서 링크 정리

## 관련 Issue

- [Issue #63](https://github.com/sys-arg/arg-ubuntu/issues/63)
- 선행 [Issue #22](https://github.com/sys-arg/arg-ubuntu/issues/22)의 Closed·Completed를 확인했다.
- 문서와 빌드 검증 기준 제품은 `cb4d3b5cac1edb976bb855b390bd2ee177af6de4`다. 종료 수정 [PR #58](https://github.com/sys-arg/arg-ubuntu/pull/58)과 Run 안내 [PR #65](https://github.com/sys-arg/arg-ubuntu/pull/65)가 반영돼 있다.

## 구현한 기능

- 제출용 안내 — [README.md](../README.md)에 프로젝트 소개와 팀원 역할, 지원 프로그램·환경, Ubuntu 의존성, `make`, `./arg --help`, 실행·종료 방법을 담았다.
- 시연 및 결과 — 실제 UTM 관측을 사용해 키 순서, 화면 출력과 종료 결과를 기록했다. 같은 후보의 자동 빌드 결과와 이전 후보의 예비 성능 측정에는 각각의 근거와 검증 범위를 연결했다.
- 사용 기술 — [Makefile](../Makefile)의 C11/GCC·pkg-config 구성, [Run 상태 표시](../src/screens_run.c)의 `program_status()`, [Help](../src/help.c)의 실제 메뉴 설명을 대조했다.

## 주요 변경 사항

- [PR54.md](PR54.md)는 PR #54에서 병합된 기존 `PR-pending-22.md`의 이름을 바로잡은 파일이다. 인수 문서와 PR #55의 참조를 갱신했다.
- 제출용 `main`에서 제외되는 개발 테스트 상대 링크 83개를 검증된 dev 커밋의 파일로 연결했다. 링크가 포함된 18개 문서의 검증 결과 본문은 유지했다.
- [빌드 PR #66](https://github.com/sys-arg/arg-ubuntu/pull/66), [UTM 인수 PR #67](https://github.com/sys-arg/arg-ubuntu/pull/67), [성능 PR #56](https://github.com/sys-arg/arg-ubuntu/pull/56)의 근거는 검토 중에도 열 수 있도록 해당 커밋을 링크했다. 성능 수치는 조건별 1회 예비 결과로 제시했다.

## 검증 결과

- Ubuntu 24.04.5 LTS aarch64 컨테이너의 별도 소스 사본에서 일반 사용자 UID 1000으로 실행했다. `pkg-config` 의존성 확인, `make clean && make`, `./arg --help`, `make -f tests/Makefile test` 통과. C 테스트 실행 파일 17종, Python PTY 29건, 컴파일 경고 0건.
- README와 기술 문서의 로컬 경로 및 고정 Git 커밋의 개발 파일을 확인하고, 두 성능 문서 앵커와 UTM 기록의 제목을 원문과 대조했다. 제출용 소스에 남는 상대 경로의 누락과 `PR-pending-22.md`의 이전 참조를 확인했다.
- 최신 Issue #63과 선행 #22를 다시 확인한 뒤 기준 dev 대비 전체 변경 목록과 diff를 검토했다. `git diff --check`를 통과했다.
- 실제 GUI 시연은 PR #67의 기존 관측을 사용했다. 릴리즈 사본의 GUI 재검수는 Issue #64의 작업이다.
