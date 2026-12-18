# PR 변경 기록 — 제출 전 종료 상태와 Stop All 결과 분리

## 관련 Issue

- [Issue #57](https://github.com/sys-arg/arg-ubuntu/issues/57): 이번 수정 범위와 검증 조건.
- [Issue #46](https://github.com/sys-arg/arg-ubuntu/issues/46): 제출 MVP 범위.
- [PR #53의 3차 독립 리뷰](https://github.com/sys-arg/arg-ubuntu/pull/53#pullrequestreview-6211337433): 수정한 두 결함의 원래 재현 근거.
- [성능평가 PR #56](https://github.com/sys-arg/arg-ubuntu/pull/56): UTM Registry 실패의 원래 보고. 이 PR은 #56이나 성능 측정 도구를 변경하지 않는다.
- 기준 dev: `51c677cae20516e2d9c9e605776f31a212c66cd7`. 필수 선행 #10·#11·#12·#21·#22의 Closed·Completed와 본문을 확인했다.

## 구현한 기능

### Stop 기한 이후 현재 상태 갱신

- 동작 — 원래 Unit이 inactive/MISSING이고 메인이 살아 있으면 기한 만료 후 Stopping 대신 Unknown을 게시한다. 종료 미확정과 프로필 보존, 과거 Stop 실패는 유지한다. Unit 조회 중 기한 초과도 같은 poll에 반영한다.
- 사용 기술 — C11 상태 분기와 기존 CLOCK_MONOTONIC 기한 검사, 실제 Linux pidfd 종료 관찰을 재사용한다. 새 신호 전송이나 자식 회수 경로를 만들지 않는다.
- 핵심 코드 — [lifecycle_manager.c](../src/lifecycle_manager.c)의 `lm_refresh()`·`lm_stop_deadline()`.

### 새 Stop All의 정리 결과 분리

- 동작 — 이전 선택 Stop에서 정리가 실패한 종료 인스턴스는 새 배치의 결과와 10초 기한으로 재관찰한다. 이전 `info.stop`은 보존하며 기한 내 정리 성공을 새 배치 성공으로 집계한다. 정리만 남은 배치도 만료되고, 늦은 물리적 정리가 실패한 요청 결과를 뒤집지 않는다. 진행 중 선택 Stop의 기한과 중복 전송 방지는 유지한다.
- 사용 기술 — 내부 레코드에 배치 정리 결과·기한을 값으로 저장하고 CLOCK_MONOTONIC으로 검사한다. Controller가 사용하는 기존 대상별 결과 조회를 같은 배치 기준에 맞춘다.
- 핵심 코드 — `lm_batch_cleanup_update()`·`lm_cleanup()`·`lm_batch_complete()`·`lm_update_batch()`·`arg_lifecycle_stop_all()`·`arg_lifecycle_stop_all_target()`.

## 주요 변경 사항

- `src/lifecycle_manager.c`: 위 두 상태·결과 결함 수정. 공개 타입·함수 시그니처·라이브러리 의존성은 유지한다.
- `tests/test_lifecycle_manager.c`: inactive/MISSING, Unit 조회 중 기한 초과, 새 배치의 이전 실패 보존, 9,999/10,000ms 및 정리 I/O 중 만료, 정리 전용 배치 재시도·만료 회귀. 정리 EBUSY는 이 테스트 번역 단위에서 주입하고 일반 경로는 실제 State Manager를 호출한다.
- `docs/lifecycle-management.md`: 현재 상태 및 배치 정리 결과 계약 보완.
- `docs/acceptance-tests.md`: 기존 역사적 결과를 보존하고 이번 수정의 증거 범위와 잔여 항목 추가.
- main.c, 제품 Makefile, Controller, Registry 제품 코드, 성능 도구와 README는 변경하지 않는다.

## 검증 결과

호스트는 macOS ARM64이며 Ubuntu 24.04.5 LTS ARM64 컨테이너의 일반 사용자 UID 1000, GCC 13으로 검증했다. 같은 계정에서 실제 systemd 통합·성능 측정을 병행하지 않았다.

- 수정 전 테스트가 만료 후 Stopping 잔존 단언에서 실패했다. 첫 수정 후에는 새 Stop All 성공 단언에서 실패했고, 두 번째 수정 후 모두 통과했다.
- 최종 수정본의 엄격 C11 제품 빌드, C 회귀 실행 파일 17/17, Python PTY 28/28, `./arg --help`를 통과했다. 전체 회귀 중 Registry·State Manager도 통과했다.
- 최종 Lifecycle 회귀의 ASan·UBSan·LeakSanitizer와 GCC `-fanalyzer -Werror`를 통과했다. 추가한 기한 경계 회귀도 최종 전체 테스트에 포함했다.
- 호스트와 Ubuntu 사본의 SHA-256이 일치했다: `src/lifecycle_manager.c`는 `ed019669046c857824bfc27929fb4ca65a9239c7fca9a7b4b28d551f0ce3abd7`, `tests/test_lifecycle_manager.c`는 `e9858489d4a9a11199ffd2981ce4bcce6ee8a61727e1f650866c0fbfc6391438`.
- 최신 Issue #57 본문과 dev SHA를 다시 확인하고, 전체 변경 경로·diff·미커밋 변경을 요구사항에 대조했다. `git diff --check`를 통과했다.
- 아래 명령을 최초 클린 빌드와 최종 변경 후 전체 회귀·분석에 사용했다.

```bash
# Ubuntu 검증 사본의 저장소 루트, 일반 사용자
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean
make CFLAGS='-std=c11 -Wall -Wextra -Werror'
make -f tests/Makefile clean
make -f tests/Makefile test CFLAGS='-std=c11 -Wall -Wextra -Werror'
./arg --help

gcc -std=c11 -Wall -Wextra -Werror -g -O1 -fno-omit-frame-pointer \
  -fno-pie -no-pie -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Iinclude tests/test_lifecycle_manager.c src/state_manager.c \
  -Wl,--wrap=clock_gettime,--wrap=calloc,--wrap=syscall -o lifecycle-sanitized
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
  UBSAN_OPTIONS=halt_on_error=1 timeout 90 ./lifecycle-sanitized
gcc -std=c11 -Wall -Wextra -Werror -fanalyzer -Iinclude \
  -c src/lifecycle_manager.c -o lifecycle-analyzed.o
```

## 미검증 항목과 한계

- UTM Ubuntu 24.04.4 ARM64에서 보고된 Registry `test_chrome_wrapper_tools`의 실패는 컨테이너에서 재현되지 않았고 기존 Registry 전체 회귀가 통과했다. 실제 원인은 미확정이며 Ready 조건을 우회하거나 제품 코드를 임의 변경하지 않았다.
- UTM VM은 정상 시작했으나 게스트 에이전트가 없고 기존 SSH 설정의 비대화형 인증도 거절돼 원본 로그에 접근하지 못했다. 화면 도구도 오류로 사용할 수 없었다. 종료 요청 후 VM이 stopped임을 확인했다. 게스트 설정·패키지는 변경하지 않았다.
- 이번 수정본의 라이브 systemd/cgroup·GUI 제품 인수와 별도 독립 리뷰는 미실행이다. 기존 제품 인수 결과와 이 fixture 회귀를 구분한다.
- State Manager의 기존 간헐적 프로필 정리 타임아웃 원인은 이번 범위에서 확정하지 않았다.
- 성능 측정의 App 우선 정책과 Agent 처리량 상충관계를 버그로 취급하거나 기본 정책을 변경하지 않았다.
