# 미설치 프로그램의 수동 설치 안내

## 관련 Issue

- [Issue #69](https://github.com/sys-arg/arg-ubuntu/issues/69)

## 구현한 기능

### Run의 수동 설치 안내

- 동작 — 미설치 Codex CLI와 Google Chrome을 선택하면 공식 설치 링크, README 링크, Back을 보여 준다. Codex CLI에는 xterm과 X11 요구 사항도 표시한다. 미설치 Claude Code와 Visual Studio Code에는 탐지 범위와 실행 미지원을 알린다.
- 사용 기술 — C11 화면 상태와 ncursesw TUI를 사용한다. Controller 스냅샷에 선택 가능한 동일 프로그램의 설치 대상이 게시된 경우에만 기존 설치 확인 화면을 사용한다. 대상이 확인 전에 사라지면 수동 안내로 돌아가고 설치 요청 전송을 막는다.
- 핵심 코드 — [src/screens_run.c](../src/screens_run.c)의 `manual_setup()`, `installable()`, `screens_run_sync()`, `screens_run_action()`.

## 주요 변경 사항

- [src/screens.c](../src/screens.c)와 [src/screens.h](../src/screens.h)에 수동 설치 화면과 입력 전환을 연결했다.
- [src/help.c](../src/help.c)의 Installation and Setup에서 Run의 수동 설치 절차를 설명한다.
- [tests/test_menu.c](../tests/test_menu.c)에서 설치 대상의 선택 가능 상태가 철회되면 요청이 전송되지 않는지 검증한다.
- [tests/pty_screens_driver.c](../tests/pty_screens_driver.c)와 [tests/test_pty_screens.py](../tests/test_pty_screens.py)에서 대상 미게시, Back·Esc, 창 크기 변경, Ready 이후 실행을 검증한다. 기존 자동 설치 연동은 설치 대상을 제공하는 시험용 Controller로 검증한다.

## 검증 결과

- Ubuntu 24.04.5 LTS ARM64 컨테이너의 일반 사용자 세션에서 저장소 복사본으로 확인했다.
- 저장소 루트에서 다음 명령을 실행했다. 제품 빌드와 CLI 도움말이 정상이며 C 테스트 실행 파일 17개와 PTY 테스트 30건을 통과했다. 작업 브랜치의 `git diff --check`도 통과했다.

  ```bash
  pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
  make clean
  make CFLAGS="-std=c11 -Wall -Wextra -Werror"
  ./arg --help
  make -f tests/Makefile test CFLAGS="-std=c11 -Wall -Wextra -Werror"
  ```

- 새 PTY 회귀 테스트를 기존 구현에서 실행했을 때 미설치 Codex CLI 선택 시 Install and Run이 표시되어 실패했다. 변경 적용 후 네 프로그램을 확인하고 설치 요청이 없음을 검증했다.
- `src/screens_run.c`와 `src/help.c`는 GCC `-fanalyzer`, `tests/test_menu.c`는 AddressSanitizer와 UndefinedBehaviorSanitizer로 검증했다.
- 실제 UTM 데스크톱의 설치 및 실행은 이 PR에서 재실행하지 않았다. 제출용 README의 Ubuntu 설치 절차는 [PR #68](https://github.com/sys-arg/arg-ubuntu/pull/68)의 내용을 릴리즈에 포함할 때 저장소 README 링크에서 확인할 수 있다.
