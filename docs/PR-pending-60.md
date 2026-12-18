# PR 등록 전 Run 탐지 경로와 GUI 실행 안내 보완

## 관련 Issue

- [Issue #60](https://github.com/sys-arg/arg-ubuntu/issues/60): 이번 구현 범위와 완료 조건.
- [Issue #22](https://github.com/sys-arg/arg-ubuntu/issues/22): 필수 선행, Closed·Completed 재확인.
- [Issue #37](https://github.com/sys-arg/arg-ubuntu/issues/37): 기존 Registry·Controller 공개 계약 유지.
- [Issue #46](https://github.com/sys-arg/arg-ubuntu/issues/46): 발표용 MVP 범위.

## 구현한 기능

### 탐지한 실행 경로 표시

- 동작 — Registry가 이미 검증·선택한 Linux 실행 파일 경로를 `Detected executable`로 Run 상세에 표시한다. PATH 밖 공식 설치 경로도 기존 탐색 결과대로 유지한다. 표시를 위한 별도 탐색은 추가하지 않는다.
- 사용 기술 — C11의 구조체와 `snprintf()`로 Registry 소유 진단 문자열을 만들고, Controller의 값 복사 스냅샷에 경로 길이를 수용한다. 기존 워커·스냅샷 수명과 공개 헤더는 유지한다.
- 핵심 코드 — [application_registry.c](../src/application_registry.c)의 `finish_program()`, [controller.c](../src/controller.c)의 `RegistryProgram`, `copy_registry_program()`.

### GUI 실행 조건과 조치 안내

- 동작 — X11·Wayland 환경 부재, 연결 검사 실패, 확인 도구 누락·확인 불가, xterm 미설치·사용 불가를 기존 검사 결과에 따라 설명한다. 확인이 불확실한 상태는 단정하지 않는다. 미설치·설치 불명·설치됐으나 준비 안 됨의 기존 판정을 유지한다.
- 사용 기술 — 기존 환경 스냅샷, 파일·ELF 검사와 `xdpyinfo`·`wayland-info` 결과를 비공개 `GuiCheck`로 함께 전달한다. 화면에서 추가 프로세스를 실행하거나 환경 변수를 임의 지정하지 않는다.
- 핵심 코드 — [application_registry.c](../src/application_registry.c)의 `gui_state()`, `runtime_detail()`, `finish_program()`.

### 현재 지원 범위 명시

- 동작 — Run 화면과 Help에서 현재 실행 지원이 Codex CLI·Chrome임을 표시한다. Claude·VS Code에는 `Run unsupported`를 붙여 설치·탐색 상태와 구분한다. Codex CLI 자체의 일반 터미널 사용과 ARG의 xterm·X11 요구 조건을 설명한다.
- 사용 기술 — 기존 ncursesw 화면 모델과 Help 항목을 사용한다. 실제 미지원 Run·자동 설치·Keep Programs 요청을 거절하는 Controller 계약은 유지한다.
- 핵심 코드 — [screens_run.c](../src/screens_run.c)의 `program_status()`, `screens_run_view()`, [help.c](../src/help.c)의 Run 항목.

## 주요 변경 사항

- `src/application_registry.c`: 진단 근거·조치 방법과 실제 선택 경로를 Registry 소유 문자열로 보관.
- `src/controller.c`: 경로를 포함한 진단 복사 공간 확장, 짧은 요청 오류 메시지는 길이를 명시해 복사.
- `src/screens_run.c`, `src/help.c`: 지원 범위·GUI 조건 안내.
- `tests/test_application_registry.c`: PATH 밖 설치, GUI 환경 부재·연결 실패·도구 부재, 정상 Ready와 경로 조회 계약 회귀.
- `tests/test_controller.c`: Registry 진단·경로의 스냅샷 복사 검증.
- `tests/pty_screens_driver.c`, `tests/test_pty_screens.py`: 상태 표시, 실행 불가 요청, 정상 Chrome 요청, Resize 회귀.
- 제품 Makefile·공개 API는 변경하지 않는다. 종료 처리 수정 #57과 그 PR #58은 별도 변경이다.

## 검증 결과

검증일은 2026-12-18이다. 기준 dev는 `51c677cae20516e2d9c9e605776f31a212c66cd7`이며, Ubuntu 24.04.5 ARM64 컨테이너에서 GCC 13.3과 일반 사용자 UID 1000으로 실행했다. 의존성은 `libsystemd ncursesw libarchive libcurl openssl json-c`다.

일반 빌드·전체 회귀는 소스 복사본 루트에서 다음 명령으로 확인했다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean
make CFLAGS="-std=c11 -Wall -Wextra -Werror"
make -f tests/Makefile clean
make -f tests/Makefile test CFLAGS="-std=c11 -Wall -Wextra -Werror"
./arg --help
```

- 결과: 경고 없는 제품 빌드, C 테스트 실행 파일 17종, PTY 29건(Controller 5·CLI 4·Layout 2·Screens 18) 통과. Help는 `Usage: arg [--help]` 출력.
- Registry·Controller C 회귀는 별도 소스 복사본에서 AddressSanitizer·UndefinedBehaviorSanitizer를 적용해 통과했다.

```bash
make -f tests/Makefile clean
make -f tests/Makefile tests/.build/test_application_registry tests/.build/test_controller \
  CFLAGS="-std=c11 -Wall -Wextra -Werror -g -O1 -fno-omit-frame-pointer -fno-pie -no-pie -fsanitize=address,undefined -fno-sanitize-recover=all"
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  timeout 120 tests/.build/test_application_registry
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  timeout 120 tests/.build/test_controller
make CFLAGS="-std=c11 -Wall -Wextra -Werror -g -O1 -fno-omit-frame-pointer -fno-pie -fsanitize=address,undefined -fno-sanitize-recover=all" \
  LDFLAGS="-no-pie -fsanitize=address,undefined"
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  CC="gcc -fsanitize=address,undefined -fno-pie -no-pie" \
  python3 tests/test_pty_screens.py ScreensPtyTest.test_run_diagnostics_preserve_presence_and_explain_gui
```

- 변경 화면의 PTY 회귀 1건도 sanitizer 적용 상태로 통과했다. 제품 링크에는 Makefile 계약에 맞게 sanitizer `LDFLAGS`를 별도로 지정했다.
- 변경된 C 모듈 4개의 GCC 정적 분석은 진단 없이 통과했다.

```bash
for source in src/application_registry.c src/controller.c src/screens_run.c src/help.c; do
  gcc -std=c11 -Wall -Wextra -Werror -fanalyzer -Iinclude \
    $(pkg-config --cflags libsystemd json-c ncursesw) -pthread \
    -c "$source" -o /tmp/arg60-analyzer-$(basename "$source").o || exit
done
```

- 최신 #60·필수 선행 #22 재조회, dev 기준 전체 diff·파일 목록 검토, 명세 대조와 `git diff --check`를 수행했다.
- GUI 프로브·User Manager의 C 테스트와 화면 PTY는 격리된 대체 구현을 사용한다. 이 PR의 변경 바이너리로 실제 UTM GUI 창, cgroup 소속, 자원 통계까지 확인한 결과는 아니다. 실제 통합 후보의 GUI·systemd 인수는 [Issue #62](https://github.com/sys-arg/arg-ubuntu/issues/62)에서 수행한다.
- 이 검토는 구현 세션의 2차 검토다. 별도 검토자의 독립 리뷰는 아직 수행하지 않았으며 Draft PR로 남긴다.
