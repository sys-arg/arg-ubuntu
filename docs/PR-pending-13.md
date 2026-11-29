# Issue #13 공통 TUI와 Activity Log

## 관련 Issue

- [Issue #13](https://github.com/sys-arg/arg-ubuntu/issues/13)
- [선행 Issue #9](https://github.com/sys-arg/arg-ubuntu/issues/9)

## 구현한 기능

### 공통 TUI와 메뉴

- 동작 — 상단 상태, 중앙 Activity Log, 하단 메뉴를 배치한다. 선택 행 전체에 배경을 적용하고 설명을 회색으로 표시한다. 방향키, Enter, Esc, Home, End와 도움말 페이지 이동을 지원한다.
- 사용 기술 — ncursesw의 색상 쌍과 키 입력을 메인 스레드에서 처리한다. 종료 시 ncurses 세션을 정리한다.
- 핵심 코드 — [tui.c](../src/tui.c)의 `arg_tui_run()`, `handle_key()`, [menu.c](../src/menu.c)의 `arg_menu_move()`, [theme.c](../src/theme.c)의 `arg_theme_row()`.

### 반응형 레이아웃

- 동작 — 터미널 크기에 따라 Full, Standard, Compact, Narrow, Scroll, Minimal을 선택한다. 화면을 줄였다 복구할 때 메뉴 경로, 선택, 도움말 및 로그 읽기 위치를 유지한다.
- 사용 기술 — `getmaxyx`와 `KEY_RESIZE`로 크기 변화를 처리하고 `mbrtowc`와 `wcwidth`로 멀티바이트 문자열을 화면 열 단위로 잘라 표시한다.
- 핵심 코드 — [layout.c](../src/layout.c)의 `arg_layout_compute()`, [tui.c](../src/tui.c)의 `draw_text()`.

### Activity Log

- 동작 — 최대 256개 이벤트의 시각, 수준, 메시지를 보관한다. 최신 페이지는 새 이벤트를 따라가고 과거 페이지는 읽기 위치를 유지한다. 읽던 기록이 버퍼에서 제거되면 가장 오래된 보존 기록부터 표시한다.
- 사용 기술 — 순환 버퍼에 메시지를 복사하고 단조 증가하는 일련번호로 로그 위치를 식별한다. 메인 스레드 콜백에서 로그 이벤트를 받아 화면을 갱신한다.
- 핵심 코드 — [logger.c](../src/logger.c)의 `arg_log_append()`, `arg_log_read()`, [tui.c](../src/tui.c)의 `scroll_log()`.

## 주요 변경 사항

- `src/tui.c`, `src/layout.c`, `src/menu.c`, `src/theme.c`, `src/logger.c`에 공통 TUI와 로그를 구현했다. 메뉴와 테마의 내부 선언은 각 소스 옆 헤더에 둔다.
- `include/tui.h`, `include/layout.h`, `include/logger.h`에 TUI 진입점, 레이아웃 계산, 로그 수명 및 조회 선언을 추가했다. 기존 명령 및 로그 함수 시그니처를 유지했다.
- `tests/test_layout.c`, `tests/test_logger.c`, `tests/test_pty_layout.py`, `tests/pty_layout_driver.c`에서 레이아웃, 순환 버퍼, ncursesw 동작을 검증한다. 기존 Makefile의 파일명 자동 등록을 사용한다.

- 2차 검증에서 `src/tui.c`의 `scroll_help()`를 수정했다. 확대 후 현재 위치가 마지막 페이지의 시작점보다 뒤에 있을 때 Page Down을 눌러도 읽던 줄이 유지된다. `arg_tui_run()`에서 `KEY_RESIZE`는 화면 갱신으로 처리한다.

## 검증 결과

- Ubuntu 24.04.4 LTS 일반 사용자(UID 1000), GCC 13.3.0, Python 3.12.3, ncursesw 6.4.20240113, `xterm-256color` PTY와 `C.UTF-8`에서 검증했다.
- 저장소 루트에서 아래 명령이 통과했다. C 테스트 3개와 Python PTY 테스트 6개(기존 CLI 4개, 공통 TUI 2개)가 통과했다. 제품 빌드 경고는 없었다.

  ```bash
  pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
  make -f tests/Makefile clean
  make clean
  make
  make -f tests/Makefile test
  ./arg --help
  git diff --check
  git diff --check dev
  ```

- `dev`와 비교한 전체 변경과 추적하지 않는 신규 파일을 검토했다. 신규 파일도 개별 공백 오류 검사를 통과했다. 수정 후 #13의 본문을 다시 조회해 인수 조건을 대조했다.

| 명세 | 확인 결과 |
| --- | --- |
| 세 영역, 메뉴 순서, 스타일 | PTY에서 상태, Activity Log, Run → Weight → Monitor → Stop → Help → Exit 순서와 선택 배경, 회색 설명, 선택 행 우측 여백 색상을 확인했다. |
| 레이아웃과 Resize | C 테스트에서 1~55행과 1~170열 조합의 영역 경계를 확인했다. PTY에서 160×50 및 120×35 Full, 80×24 Standard, 60×20 Compact, 40×15 Narrow, 35×12 Scroll, 30×10 및 10×3 Minimal을 확인했다. Resize 중 프로세스 유지와 절대 커서 좌표의 화면 범위, 복구 후 메뉴·선택·로그를 확인했다. |
| 키 입력과 종료 | 방향키, Enter, Esc, Page Up/Down, Home/End를 실제 PTY에 입력했다. 확대 직후 Help의 Page Down 회귀 사례와 정상 종료 후 터미널 속성 복구를 확인했다. |
| UTF-8 폭 | 코드에서 `mbrtowc`, `wcwidth`, 실제 열 수를 확인했다. PTY에서 긴 한글 로그의 UTF-8 디코딩, 좁은 화면에서의 잘림과 넓은 화면에서의 전체 텍스트를 확인했다. |
| 로그 보존과 스크롤 | C 테스트에서 최대 256개 유지, 덮어쓰기 순서, 시각·수준 보존, 메시지 복사, 잘못된 입력의 무변경을 확인했다. PTY에서 이벤트 수신 중 과거 위치 고정과 최신 페이지 복귀를 확인했다. |
| 반복 기록과 스레드 경계 | PTY 세션의 최종 로그 일련번호가 주입한 이벤트 수와 일치했다. 코드 검토에서 메인 스레드 진입점의 ncurses 호출과 이벤트 처리 경계를 확인했다. |

- 로그 C 테스트에 AddressSanitizer와 UndefinedBehaviorSanitizer를 적용했다. LeakSanitizer가 실행 환경에서 실패해 누수 검사를 끈 상태로 다시 실행했고, 주소·정의되지 않은 동작 검사는 통과했다.

  ```bash
  gcc -std=c11 -Wall -Wextra -fsanitize=address,undefined -g -Iinclude tests/test_logger.c -o tests/.build/logger-sanitized
  ASAN_OPTIONS=detect_leaks=0 tests/.build/logger-sanitized
  ```

- PTY 드라이버가 공개 TUI 진입점을 직접 호출했다. 제품 `./arg`의 무인자 실행 경로에는 TUI 연결이 없어 해당 경로의 초기 화면은 미검증이다. #19의 제품 기능 화면 Resize, 외부 앱 실행 로그 분리 및 systemd·cgroup·GUI는 후속 연동에서 검증해야 한다.
