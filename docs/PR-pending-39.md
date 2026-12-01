# PR 번호 대기 — State I/O 설치 루트 조회 API

## 관련 Issue

- [Issue #39](https://github.com/sys-arg/arg-ubuntu/issues/39)
- [선행 Issue #11](https://github.com/sys-arg/arg-ubuntu/issues/11) · [기존 PR #38](https://github.com/sys-arg/arg-ubuntu/pull/38)
- [Issue #12](https://github.com/sys-arg/arg-ubuntu/issues/12) · [Issue #15](https://github.com/sys-arg/arg-ubuntu/issues/15) · [Issue #18](https://github.com/sys-arg/arg-ubuntu/issues/18)
- [준우의 API 합의](https://github.com/sys-arg/arg-ubuntu/issues/12#issuecomment-7301401558) · [봉기의 API 합의](https://github.com/sys-arg/arg-ubuntu/issues/12#issuecomment-7301670678)

## 구현한 기능

### 설치 루트 경로 및 FD 조회

- 동작 — 초기화에서 확정한 절대 설치 경로를 `ArgStateIo`에 보관한다. 이후 HOME과 XDG 설정이 바뀌어도 초기화한 경로를 기준으로 조회한다. 성공 시 호출자가 소유하는 절대 경로 복사본과 디렉터리 FD 복제본을 반환한다. 각 자원은 `ArgStateIo`를 닫은 뒤에도 독립적으로 `free()`와 `close()`로 해제할 수 있다.
- 사용 기술 — 기존 구성 요소별 `openat(O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)` 경로 탐색을 생성 없이 실행한다. 기존 소유권과 권한 검사를 적용한 후, 다시 연 경로와 내부 FD의 `fstat()` 결과에서 `st_dev`와 `st_ino`를 대조한다. `fcntl(F_DUPFD_CLOEXEC)`로 내부 FD를 원자적으로 복제하고 `strdup()`으로 독립 문자열을 만든다.
- 오류 처리 — NULL 인자는 `ARG_INVALID`다. 경로가 삭제되거나 교체된 경우, 링크·소유권·권한 검사나 자원 획득이 실패한 경우에는 `ARG_FAILED`를 반환한다. 성공 전까지 전달된 출력은 `NULL`과 `-1`로 유지하고, 다시 연 FD와 불완전한 반환 자원을 회수한다.
- 핵심 코드 — [src/state_io.c](../src/state_io.c)의 `resolve_apps_path()`, `open_apps_directory()`, `arg_state_apps_root()`

## 주요 변경 사항

- [include/state_io.h](../include/state_io.h) — 공개 API, 반환값, 자원 소유권과 수명, 동시 호출 제약을 기록했다.
- [src/state_io.c](../src/state_io.c) — 설치 루트 절대 경로를 보관하고, 기존 경로 검증을 생성 없는 조회에서도 재사용한다. 초기화 실패 및 종료 시 저장한 경로를 해제한다.
- [tests/test_state_io.c](../tests/test_state_io.c) — 격리된 XDG fixture에 경로 선택, 재검증, 자원 독립성과 실패 경로 테스트를 추가했다.

## 검증 결과

Ubuntu 24.04.4 LTS WSL2 일반 사용자(UID 1000), 커널 `6.18.33.2-microsoft-standard-WSL2`, GCC 13.3.0에서 저장소 루트를 기준으로 실행했다. 기준 커밋은 `origin/dev`의 `6b01efc`다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean
make
make -f tests/Makefile clean
make -f tests/Makefile tests/.build/test_state_io
tests/.build/test_state_io
make -f tests/Makefile test
./arg --help
git diff --check
git diff --check origin/dev
git status --short
```

- 명령은 모두 종료 코드 0이었다. 빌드 경고는 없었고, State I/O를 포함한 C 테스트 7개와 PTY 테스트 6개가 모두 통과했다.
- XDG 절대 경로와 HOME 기본 경로를 확인했다. 빈 값·미설정·상대 XDG 값의 기본 경로 처리와 초기화 이후 HOME/XDG 변경에도 기존 루트가 유지되는 동작을 검증했다.
- 절대 경로와 FD의 장치·inode 일치, `FD_CLOEXEC`, 반복 조회 자원의 독립적 해제, 반환 자원 해제 후 State I/O 접근과 State I/O 종료 후 반환 FD·문자열 사용을 확인했다.
- 루트 이동·삭제, 다른 디렉터리로 교체, 외부 심볼릭 링크, 원본 inode를 가리키는 중간 심볼릭 링크, 권한 위반과 모의 소유권 위반이 거절됐다. 조회가 누락된 경로를 재생성하지 않는 것도 확인했다.
- NULL 인자, `EMFILE`을 주입한 FD 복제 실패, `ENOMEM`을 주입한 반환 경로 복사 실패에서 출력 초기화와 FD 회수를 확인했다. 반복 성공 및 실패에서도 열린 FD 수가 유지됐다.
- 2차 검증에서 최신 Issue 본문과 댓글을 다시 조회하고, 완료 조건을 코드·테스트 및 `origin/dev` 대비 변경 사항과 대조했다. 기존 State I/O 및 Controller 잠금 테스트도 통과했다.
- 동일성은 경로 재검증 시점의 계약이다. 반환 후 경로가 이동하거나 교체될 수 있으며 열린 FD는 고정된 디렉터리를 가리킨다. 적극적인 동시 경로 교체, 초기화 중 모든 할당 지점의 실패 주입, #12·#15·#18 실제 호출부와의 통합은 미검증이다.
