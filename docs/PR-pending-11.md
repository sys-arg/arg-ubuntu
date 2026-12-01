# PR 번호 대기 — XDG 경로·원자적 상태 저장·Controller 잠금

## 관련 Issue

- [Issue #11](https://github.com/sys-arg/arg-ubuntu/issues/11)
- [선행 Issue #9](https://github.com/sys-arg/arg-ubuntu/issues/9)
- [UID별 잠금 범위 승인](https://github.com/sys-arg/arg-ubuntu/issues/11#issuecomment-7299150744)

## 구현한 기능

### 관리 디렉터리와 경계 검사

- 동작 — XDG 환경변수 또는 HOME 기본 경로에서 상태, 상태 아래 `instances`, 설치 아래 `arg/apps`를 구분한다. 관리 디렉터리는 유효 사용자 소유의 비공개 디렉터리로 열고 파일 API에는 단일 파일명만 받는다.
- 사용 기술 — `mkdirat`, `openat`과 `O_NOFOLLOW`로 디렉터리를 구성 요소별로 연다. 파일을 열기 전에 `fstatat`으로 특수 파일을 거절하고, 열린 FD를 `fstat`으로 재검사한다. 동시에 원자 교체가 일어나 기존 디렉터리 엔트리가 제거돼도 읽기 FD가 가리키는 이전 일반 파일을 읽을 수 있다.
- 핵심 코드 — [src/state_io.c](../src/state_io.c)의 `arg_state_io_open()`, `open_base()`, `arg_state_open_read()`

### 원자적 상태 저장

- 동작 — 같은 디렉터리에 임시 파일을 만든 뒤 직렬화된 바이트를 모두 저장하고 교체한다. 쓰기와 교체 오류에서는 기존 파일을 보존하고 해당 호출의 임시 파일을 정리한다.
- 사용 기술 — `getrandom`과 `O_CREAT | O_EXCL`로 임시 파일을 만들고 `write`, `fsync`, `renameat`을 사용한다. 실패 경로에서는 해당 이름에 `unlinkat`을 적용한다.
- 핵심 코드 — [src/state_io.c](../src/state_io.c)의 `arg_state_write()`

### Controller 잠금

- 동작 — 같은 UID의 Controller가 동일 systemd User Manager와 ARG slice를 제어하므로 `/run/user/<유효 UID>/arg/controller.lock`을 공유한다. 경합은 `ARG_BUSY`, runtime 누락·안전성 검사 실패는 `ARG_FAILED`를 반환한다. 호출자는 실패 시 Controller 시작을 중단한다. 상태 I/O 초기화와 파일 접근은 runtime 없이도 가능하다.
- 사용 기술 — `geteuid()`와 고정된 `/run` 경로로 환경변수와의 의존성을 제거한다. `openat` 및 `O_NOFOLLOW`로 구성 요소를 열고, 디렉터리와 단일 링크 일반 파일의 소유권·권한을 검사한다. `flock(LOCK_EX | LOCK_NB)`와 `O_CLOEXEC`를 사용하고, 해제 후에도 잠금 파일의 inode를 유지한다.
- 핵심 코드 — [src/state_io.c](../src/state_io.c)의 `open_lock_directory()`, `arg_state_lock()`

## 최종 코드 리뷰

- `fstatat` 검사와 `renameat` 사이에 디렉터리 엔트리가 바뀔 수 있다. `renameat`과 실패 정리의 `unlinkat`은 해당 디렉터리 FD에서 이름을 처리하며 최종 심볼릭 링크를 따라가지 않는다. 임시 파일은 비공개 디렉터리에서 배타적으로 생성하고, 충돌 시 새 이름을 시도한다.
- 저장 경계는 검증한 디렉터리 FD에 고정된다. 동일 UID 프로세스나 관리자가 디렉터리와 엔트리를 직접 옮기거나 임시·잠금 이름을 교체할 권한까지 격리하는 모델은 아니다. 동시 이름 교체, 프로세스 강제 종료 및 파일시스템 오류에서는 임시 파일 정리가 남을 수 있다.
- 승인 댓글에 따라 이전 `$XDG_STATE_HOME/arg/controller.lock`의 상태 루트별 잠금을 UID별로 변경했다. 잠금은 같은 runtime 파일시스템을 공유하는 프로세스 간에 적용된다.
- Issue #11의 원자 교체 및 오류 보존 조건에 따라 파일 `fsync` 이후 `renameat`을 유지한다. 전원 손실 후 디렉터리 엔트리 지속성은 명세에 포함되어 있지 않다.
- Registry는 사용자 설치 후보의 절대 경로가 필요하다. 설치 워커와 VS Code 대체 설치는 사용자 전용 작업 디렉터리를 사용하며, VS Code 아카이브는 검증된 하위 디렉터리에 배치해야 한다. 후속 협의에서 검증된 설치 루트의 절대 경로 조회와 설치 작업용 디렉터리 FD 및 상대 하위 디렉터리 계약을 검토한다. [Issue #12](https://github.com/sys-arg/arg-ubuntu/issues/12) · [Issue #15](https://github.com/sys-arg/arg-ubuntu/issues/15) · [Issue #18](https://github.com/sys-arg/arg-ubuntu/issues/18)

## 주요 변경 사항

- [include/state_io.h](../include/state_io.h) — 디렉터리 구분, 공개 함수, 반환값과 FD 소유권을 정의한다.
- [src/state_io.c](../src/state_io.c) — 경로 해석, 파일 읽기·원자 교체, Controller 잠금을 구현한다.
- [tests/test_state_io.c](../tests/test_state_io.c) — 임시 XDG 및 runtime 디렉터리에서 저장과 실패 보존, 경계 검사, 프로세스 간 잠금 및 exec 상속 차단을 검증한다. 테스트 실행 파일에서만 `open`과 `fstat`을 대체해 시스템 runtime과 분리한다.
- [tests/Makefile](../tests/Makefile) — 기존 자동 등록 방식에 `test_state_io`의 오브젝트 링크, 빌드 규칙과 헤더 의존성을 추가한다.

## 검증 결과

- Ubuntu 24.04.4 LTS, 일반 사용자(UID 1000), 저장소 루트, 기준 `origin/dev` 커밋 `947315c`에서 실행했다.
- `/run`과 `/run/user`는 UID 0 소유의 `0755`이며, `/run/user/1000`은 UID 1000 소유의 `0700` 디렉터리다. `XDG_RUNTIME_DIR`은 `/run/user/1000`이었고 systemd User Manager 255.4는 `running` 상태였다.
- 아래 명령은 실제 호스트 사용자 세션에서 종료 코드 0으로 완료됐다. GCC 경고는 없었으며 `./arg --help`는 사용법을 출력했다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make -f tests/Makefile tests/.build/test_state_io && tests/.build/test_state_io
make clean && make
make -f tests/Makefile clean && make -f tests/Makefile test
./arg --help
git diff --check origin/dev
```

- 기준 결과와 비교해 기존 C 테스트 6개, CLI PTY 4개, 레이아웃 PTY 2개가 모두 통과했다. 새 `test_state_io`도 통과했다.
- 상태 I/O 테스트는 XDG 설정·미설정·빈 값·상대 경로, 디렉터리 소유권·권한, 이전 FD의 내용 보존, 부분 쓰기 및 `renameat` 오류 시 원본과 별도 임시 파일 보존, 경로 이탈과 외부 링크 거절, 잠금 경합·재획득·FD 회수·exec 상속 차단을 확인했다.
- 최종 리뷰에서 NULL 및 범위 밖 enum, HOME 미설정·상대 경로, FIFO와 디렉터리 거절, `fsync` 실패 보존 및 정리, SIGKILL 후 잠금 재획득, 반복 성공·실패 시 FD 수를 검증했다. UID별 잠금 변경 후에는 다른 프로세스에서 HOME 및 세 XDG 변수를 바꿔도 중복 획득이 거절되고, 정상 해제 후 같은 inode에서 재획득함을 확인했다. runtime 누락·권한 오류와 심볼릭·하드 링크 거절, 잠금 경로 실패 후 상태 I/O 초기화·읽기·쓰기도 통과했다.
- 2차 검증에서 최신 Issue 본문과 승인 댓글을 다시 읽고, `origin/dev` 기준 변경 및 미추적 파일을 완료 조건과 대조했다.
- 샌드박스에서는 호스트의 루트 소유자가 UID 65534로 매핑돼 초기 경로 검사가 거절됐다. 단위 및 회귀 테스트는 실제 일반 사용자 세션에서 통과했다.
- 실제 runtime은 세션·권한 조회만 수행했다. 실제 Controller 잠금과 설치·정책 모듈의 통합, 적극적인 동일 UID 경쟁, 전원 손실 후 지속성, 메모리 할당 및 임시 파일 삭제 자체의 오류 주입은 미검증이다.
