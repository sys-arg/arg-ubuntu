# PR 등록 전 Ubuntu 빌드·회귀 검수 기록

## 관련 Issue

- [Issue #61](https://github.com/sys-arg/arg-ubuntu/issues/61): 기본 빌드·개발 회귀 검수와 최종 후보 검수 조건.
- [Issue #22](https://github.com/sys-arg/arg-ubuntu/issues/22): 필수 선행 Closed·Completed 재확인.
- [Issue #46](https://github.com/sys-arg/arg-ubuntu/issues/46): Ubuntu 24.04·C11 MVP 기준.

## 구현한 기능

### 빌드 재현 절차와 검증 근거

- 동작 — 현재 dev 커밋 `2df68171099228eb2ab78b1e62f439ce02978380`의 깨끗한 사본에서 기본 자동 빌드·전체 회귀·엄격 빌드를 확인하고 소스 SHA, 도구·라이브러리 버전, 명령과 반환값을 기록한다.
- 사용 기술 — Git archive로 검증 소스를 고정하고, Ubuntu ARM64 일반 사용자 컨테이너의 GCC·GNU Make·pkg-config로 제품을 빌드했다. Python 3 PTY는 기존 개발 회귀에만 사용했다.
- 핵심 경로 — [build-verification.md](build-verification.md), 기존 [Makefile](../Makefile)의 `all`, `arg`, `build/%.o`, 기존 [tests/Makefile](../tests/Makefile)의 `test`, `test-c`, `test-pty`.

### 오류 동작과 검증 경계

- 동작 — 의존성 확인 실패 시 명확한 빌드 중단과 clean 가능 여부를 확인한다. 현재 dev와 최종 제출 후보, 대체 백엔드 회귀와 실제 GUI 인수를 구분한다.
- 사용 기술 — Makefile만 복사한 빈 디렉터리에서 `PKG_CONFIG=false`로 의존성 부재를 모의했다. 실제 시스템 패키지를 제거하거나 설치하지 않았다.
- 핵심 경로 — [build-verification.md](build-verification.md)의 엄격 빌드·의존성 오류 및 최종 후보 재검수 기록.

## 주요 변경 사항

- `docs/build-verification.md`: 2026-12-18 Ubuntu 빌드 검증 기록과 재현 절차 추가.
- `docs/PR-pending-61.md`: 이 PR의 변경·검증 기록. PR 번호 확정 후 해당 번호로 변경한다.
- 실제 빌드 결함을 발견하지 않아 제품 소스·루트 Makefile·tests/Makefile·의존성·공개 계약은 변경하지 않는다.

## 검증 결과

- 환경: Ubuntu 24.04.5 ARM64, UID/GID 1000, GCC 13.3, GNU Make 4.3, Python 3.12.3, pkg-config 1.8.1.
- `pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c`: 반환값 0.
- `make clean && make && make -f tests/Makefile test`: 반환값 0. C 17종·PTY 29건 통과.
- 기본 빌드 직후 `test -x arg`, `test ! -e tests/.build`, `make -q`: 모두 반환값 0. 제품 출력과 개발 테스트 분리 확인.
- `make clean && make CFLAGS="-std=c11 -Wall -Wextra -Werror"`: 반환값 0, 경고 없음.
- 기본·엄격 빌드의 `./arg --help`: 반환값 0, `Usage: arg [--help]` 출력.
- `readelf -h arg`, `gcc -dumpmachine`: ELF64 AArch64, aarch64-linux-gnu 확인.
- 별도 Makefile 복사본의 `make PKG_CONFIG=false`: 예상한 반환값 2와 Missing pkg-config dependencies 안내. `make clean PKG_CONFIG=false`: 반환값 0.
- Makefile 두 파일의 SHA-256을 호스트 작업 트리와 컨테이너 검증 사본에서 대조해 일치 확인.
- 최신 Issue·선행 완료 상태 재조회, 검증 dev SHA·전체 변경 범위·문서 대조와 `git diff --check` 수행. 구현 세션의 2차 검토이며 별도 검토자의 독립 리뷰는 미실시다.
- 문서만 추가하므로 sanitizer·정적 분석은 추가 실행하지 않았다. 상세 실행 절차와 환경 버전은 [빌드 검증 기록](build-verification.md)에 포함한다.
- 미검증: 실제 UTM GUI·systemd·cgroup 인수는 [Issue #62](https://github.com/sys-arg/arg-ubuntu/issues/62)에 남긴다. 이 컨테이너에는 GUI·사용자 D-Bus가 없다.
- 최종 후보 재검수 대기: 종료 수정 [PR #58](https://github.com/sys-arg/arg-ubuntu/pull/58) 등 채택할 변경이 dev에 반영된 후 기본 빌드·전체 회귀·엄격 빌드·Help를 다시 실행하고 기록을 갱신해야 한다. 이 PR은 현재 dev 검증 기록을 먼저 제공하는 부분 작업이며 #61을 자동 종료하지 않는다.
