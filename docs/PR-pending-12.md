# Application Registry 구현 변경 기록

## 관련 Issue

- [Issue #12](https://github.com/sys-arg/arg-ubuntu/issues/12), [최소 연동 계약 제안](https://github.com/sys-arg/arg-ubuntu/issues/12#issuecomment-7309744527), [최종 합의](https://github.com/sys-arg/arg-ubuntu/issues/12#issuecomment-7309839532)
- 필수 선행 [#11](https://github.com/sys-arg/arg-ubuntu/issues/11), [#39](https://github.com/sys-arg/arg-ubuntu/issues/39)는 Closed/Completed다. [PR #38](https://github.com/sys-arg/arg-ubuntu/pull/38), [PR #42](https://github.com/sys-arg/arg-ubuntu/pull/42)
- 공용 계약과 정책 범위를 확인했다. [#37](https://github.com/sys-arg/arg-ubuntu/issues/37), [PR #41](https://github.com/sys-arg/arg-ubuntu/pull/41), [PR #40](https://github.com/sys-arg/arg-ubuntu/pull/40)
- 후속 설치, 실행, VS Code 배치 담당 이슈다. [#15](https://github.com/sys-arg/arg-ubuntu/issues/15), [#17](https://github.com/sys-arg/arg-ubuntu/issues/17), [#18](https://github.com/sys-arg/arg-ubuntu/issues/18)

## 구현한 기능

### 카탈로그와 읽기 전용 자동 탐색

- 동작 — Registry가 Agent의 `codex`·`claude`, App의 `chrome`·`vscode`를 소유한다. 관리 경로, PATH의 디렉터리 순서, 공식 설치 후보 순으로 탐색한다. 부적합 후보는 발견 경로·출처·사유를 남기고 다음 후보로 넘어간다. 후보와 진입점, 실제 네이티브 대상은 각각 조회할 수 있다. 이 경로는 기존 설치와 사용자 환경을 그대로 사용한다.
- 사용 기술 — C11, `O_PATH`, `fstat()`, `faccessat2()`와 읽기 전용 ELF·PE 파싱을 사용한다. 제품별 설치 구조, 런처 형태 및 정적 식별 정보를 함께 확인한다. 정적 식별의 목적은 로컬 설치본 분류다. 공식 배포 파일의 서명·체크섬 검증은 설치기 책임이다.
- 핵심 코드 — [src/application_registry.c](../src/application_registry.c)의 `catalog`, `find_program()`, `inspect_candidate()`, `inspect_elf()`.

| 프로그램 | 탐색·검증 | 확인 가능한 버전 |
| --- | --- | --- |
| Codex CLI | PATH, 공식 standalone 사용자 위치, 일반 시스템 위치. standalone 및 릴리즈 ELF의 정적 식별 정보, 알려진 npm JS 런처와 `@openai/codex` 메타데이터, 호스트 Linux npm payload를 함께 확인한다. JS 진입점에만 Linux Node를 요구한다. PE, Windows shim, Windows npm payload만 있는 설치는 거절한다. | npm 메타데이터, 공식 standalone 릴리즈 정보 |
| Claude Code | PATH, `~/.local/bin/claude`에서 버전별 네이티브 실행 대상으로 이어지는 공식 구조, 일반 시스템 위치, 네이티브 npm 실행 대상. 네이티브 배포의 제품 식별 정보를 확인한다. 구형 JavaScript 전용 Claude 런처, Windows 실행 파일 및 shim은 거절한다. | 공식 버전 경로, 연결된 npm 메타데이터 |
| Google Chrome | `google-chrome-stable`, `google-chrome`, `/opt/google/chrome`의 공식 패키지 구조. 지원하는 두 공식 래퍼의 전체 명령 순서와 경로 계산을 확인한 뒤 형제 `chrome` ELF, 제품 표식, 동반 리소스를 대조한다. PE와 Chrome 식별 근거가 없는 Chromium 계열 후보는 거절한다. | 실제 파일을 포함한 dpkg 패키지의 설치 버전 |
| VS Code | PATH의 `code`, 공식 deb 위치, 관리 tar.gz 진입점. `applicationName=code`와 전체 제품 이름을 확인하고, Desktop CLI 리소스와 ELF 매핑 구간에 기록된 Electron 퓨즈 구조·런타임 표식을 대조한다. Windows/WSL 래퍼, PE와 Server Remote CLI를 거절한다. Desktop ELF를 실행 경로로 제공한다. | Desktop 배포의 `package.json` |

배포 구조의 출처다. [Codex 공식 설치기](https://github.com/openai/codex/blob/main/scripts/install/install.sh), [Codex npm 런처](https://github.com/openai/codex/blob/main/codex-cli/bin/codex.js), [Claude Code 설치 문서](https://code.claude.com/docs/en/setup), [Chrome 패키지 정의](https://chromium.googlesource.com/chromium/src/+/refs/heads/main/chrome/installer/linux/BUILD.gn), [Chrome 공식 래퍼](https://raw.githubusercontent.com/chromium/chromium/main/chrome/installer/linux/common/wrapper), [VS Code Linux 런처](https://github.com/microsoft/vscode/blob/main/resources/linux/bin/code.sh), [VS Code Windows 런처](https://github.com/microsoft/vscode/blob/main/resources/win32/bin/code.sh), [Electron 퓨즈 구조](https://github.com/electron/electron/blob/main/docs/tutorial/fuses.md)

### 관리 설치물의 경계 및 교체 확인

- 동작 — 관리 진입점은 `vscode/current/code`다. `current`의 상대 링크와 중간 경로를 따라 실제 Desktop 파일을 확인한다. 경계 이탈, 순환, 끊긴 링크, 잘못된 파일 유형, 실행 권한 부족과 대상 교체를 진단한다. 관리 후보가 부적합하면 외부 탐색을 계속한다. 설치 루트 자체의 동일성·신뢰성 검증 실패는 전체 스캔에 반영한다.
- 사용 기술 — `arg_state_apps_root()`의 절대 경로 사본과 소유 FD, `openat2(RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS)`, FD 기준 이름 해석과 장치·inode·파일 상태 대조를 사용한다. 외부 VS Code 경로는 `openat()`과 `readlinkat()`으로 각 구성 요소를 고정해 관리 트리에 들어가는 PATH 별칭을 차단한다. Node까지 확인한 뒤 모든 선택 경로를 다시 대조한다. 교체가 감지되면 해당 프로그램을 한 번 더 탐색하고 새 선택의 런타임 요건과 전체 선택 경로를 다시 확인한다. 설치 루트도 State I/O로 재검증한다.
- 핵심 코드 — [src/application_registry.c](../src/application_registry.c)의 `open_file()`, `check_current_link()`, `selection_matches()`, `root_matches()`.

### 런타임과 Ready

- 동작 — 설치 존재, 실행 파일 검증, 런타임 상태를 독립적으로 게시한다. Agent는 xterm과 X11/XWayland를, App은 X11/XWayland 또는 Wayland를 요구한다. 공통으로 systemd-run과 사용자 Manager, 선택한 진입점의 ELF 로더·인터프리터가 확인되어야 한다. npm Codex는 Linux Node도 확인한다. 현재 게시된 결과의 Present, Executable Passed, Runtime Passed 및 검증된 절대 경로가 모두 있어야 Ready다.
- 사용 기술 — 기존 libsystemd로 `/run/user/<uid>/bus`의 Manager Version을 비동기로 읽는다. 연결 시작 전부터 응답 해석까지 하나의 단조 시계 마감 시간을 적용한다. 명시적인 서비스 부재·거부는 Failed이며, 응답 지연·형식 오류처럼 상태를 확정할 수 없는 경우는 Unknown이다. 선택적 GUI 검사는 고정 시스템 위치의 검증된 `xdpyinfo`, `wayland-info`로 실제 연결을 확인한다. 확인된 연결 실패는 Failed이고, 환경변수나 소켓만 발견했거나 검사 수단 부족·시간 초과·비정상 종료가 있으면 Unknown이다. 버전은 배포 메타데이터를 사용한다. [비동기 sd-bus 호출](https://www.freedesktop.org/software/systemd/man/latest/sd_bus_call_async.html)
- 조회 제한 — 각 GUI 조회와 Manager 전체 조회는 1초다. GUI는 stdout·stderr를 합쳐 128 KiB까지만 읽고 보관하거나 기록하지 않는다. WSLg의 실제 `xdpyinfo` 응답이 95,498바이트여서 128 KiB를 선택했다. 위임은 고정 argv, 닫힌 stdin에 해당하는 `/dev/null`, 허용한 최소 환경, CLOEXEC와 고정한 실행 FD를 사용한다. 초과 또는 실패 시 조회 소유자가 자기 자식의 프로세스 그룹을 정리하고 `waitpid()`로 회수한다. GUI 도구는 선택 검사 도구다. 빌드에는 기존 `libsystemd`와 `json-c`를 사용한다.
- 핵심 코드 — [src/application_registry.c](../src/application_registry.c)의 `command_state()`, `manager_state()`, `gui_state()`, `run_probe()`, `finish_program()`, `get_path()`.

### 공개 API, 결과 수명과 스레드 책임

- 소유 스레드가 `create()`와 `begin()`을 호출하고, 동기화된 방식으로 스캔을 작업 스레드에 넘긴다. 작업 스레드는 살아 있는 `ArgStateIo`로 `collect()`를 호출한다. 완료한 스캔은 소유 스레드의 `publish()`가 소비한다. 작업 배정 실패 시 수집하지 않은 스캔도 `publish()`로 회수한다. `cancel()`로 시도 번호를 폐기할 수 있고, 그 시도의 늦은 결과는 게시하지 않고 회수한다. Registry를 파괴하기 전에 모든 스캔을 반환하며 State I/O는 수집이 끝난 뒤 닫는다.
- `find()`, `group()`와 `dependencies()`가 빌려주는 이전 결과는 다음 성공 게시 또는 파괴까지 유효하다. 스캔 중·실패 시 `current_view()`가 Unknown 검사를 반환하고 `verified_path()`와 `ready_path()`가 경로를 차단한다. 실패는 성공 세대와 기존 차용 데이터를 보존한다.
- Setup은 의존성 결과에서 xterm의 `presence`와 실행 검사 `state`를 각각 사용한다. `Absent/Failed`와 `Present/Failed`를 구분하므로 설치된 xterm을 누락으로 간주해 재설치를 제안할 필요가 없다.
- Controller는 ID로 `ready_path()`를 조회하고 차용 기간 안에 경로와 argv를 복사한다. 실행 위임 전 현재 세대를 다시 확인한다. 파일과 실행 환경의 최종 재확인은 실행 모듈 책임이다. Controller–TUI의 콜백과 공개 타입은 기존 계약을 사용한다.
- 핵심 코드 — [include/application_registry.h](../include/application_registry.h)의 공개 계약과 [src/application_registry.c](../src/application_registry.c)의 `arg_registry_begin()`, `arg_registry_collect()`, `arg_registry_publish()`, `arg_registry_current_view()`.

## 주요 변경 사항

- [include/application_registry.h](../include/application_registry.h), [src/application_registry.c](../src/application_registry.c) — Registry 상태·카탈로그, 후보 검증, 실행 준비와 갱신 API.
- [tests/test_application_registry.c](../tests/test_application_registry.c) — 제품 Registry·State I/O를 링크하는 격리 테스트와 읽기 전용 `--host` 진단.
- [tests/Makefile](../tests/Makefile) — 기존 자동 등록에 Registry 객체, 헤더 추적과 링크 항목 추가. 제품은 기존 루트 빌드의 `src/*.c` 등록을 사용한다.

## 검증 결과

### 환경 및 실행 명령

Ubuntu 24.04.4 LTS, WSL2 커널 6.18.33.2, x86-64, 일반 사용자 UID 1000, GCC 13.3.0, cgroup v2에서 저장소 루트 기준으로 실행했다. 기능별 TUI를 포함한 `bbe4348cddeb0be5ff21c009fdbb8afee6e8fd96`에서 `HEAD`, 로컬 `origin/dev`, 원격 `dev`가 일치했다. [PR #43](https://github.com/sys-arg/arg-ubuntu/pull/43)

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean
make
make -f tests/Makefile clean
make -f tests/Makefile test
./arg --help
git diff --check
git status --short --branch
tests/.build/test_application_registry --host
```

최종 실행에서 위 명령은 모두 종료 코드 0이었다. 제품 빌드 경고 0건, C 테스트 실행 파일 11개, Python PTY 24개(4·3·2·15개)가 통과했다. 이전 샌드박스 환경에서는 `/tmp`의 소유 UID 65534 때문에 기존 State I/O 초기화가 실패했다. 이번 최종 검증은 Ubuntu 일반 사용자 환경에서 수행해 Registry와 기존 State I/O를 모두 실행했다.

```bash
arg_vscode_verify_dir=/tmp/arg-vscode-1.148.0-check-tE3UZK
gcc -std=c11 -Wall -Wextra -Werror -Iinclude $(pkg-config --cflags libsystemd json-c) \
  -g -O1 -fno-omit-frame-pointer -fno-pie -no-pie \
  -fsanitize=address,undefined -fno-sanitize-recover=all \
  tests/test_application_registry.c src/application_registry.c src/state_io.c \
  -Wl,--wrap=open,--wrap=openat,--wrap=fstat,--wrap=calloc \
  -Wl,--wrap=sd_bus_new,--wrap=sd_bus_set_address,--wrap=sd_bus_set_bus_client,--wrap=sd_bus_start \
  -Wl,--wrap=sd_bus_set_method_call_timeout,--wrap=sd_bus_call_method_async,--wrap=sd_bus_process,--wrap=sd_bus_wait,--wrap=sd_bus_unref \
  -Wl,--wrap=sd_bus_message_get_error,--wrap=sd_bus_message_read \
  $(pkg-config --libs libsystemd json-c) -pthread \
  -o "$arg_vscode_verify_dir/test_registry_sanitized"
gcc -std=c11 -Wall -Wextra -Werror -fanalyzer -Iinclude \
  $(pkg-config --cflags libsystemd json-c) -c src/application_registry.c \
  -o "$arg_vscode_verify_dir/application_registry.analyzer.o"
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  "$arg_vscode_verify_dir/test_registry_sanitized"
```

ASan, UBSan, 누수 검사와 GCC `-fanalyzer`는 최종 실행에서 종료 코드 0이다. 반복 탐색의 FD 수와 자식 회수도 Registry 테스트에서 확인했다.

### 실제 Ubuntu 읽기 전용 탐색

| ID | 발견 및 선택 | 검증된 경로 → 실제 대상 | Presence / Executable / Runtime | 버전 및 원인 |
| --- | --- | --- | --- | --- |
| `codex` | PATH `/usr/local/bin/codex` 선택 | `/usr/local/lib/node_modules/@openai/codex/bin/codex.js` → `/usr/local/lib/node_modules/@openai/codex/node_modules/@openai/codex-linux-x64/vendor/x86_64-unknown-linux-musl/bin/codex` | Present / Passed / Failed | 0.172.0. Linux Node 확인, xterm 누락 |
| `claude` | 후보 없음 | — | Absent / Unknown / Unknown | 버전 미확인, Linux 설치 미발견 |
| `chrome` | PATH `/usr/bin/google-chrome-stable` 선택 | `/opt/google/chrome/google-chrome` → `/opt/google/chrome/chrome` | Present / Passed / Passed | 158.0.8127.88-1, Ready |
| `vscode` | Windows 사용자 경로의 `Microsoft VS Code/bin/code`, `code.cmd` 발견. 둘 다 WSL 래퍼로 거절 | — | Absent / Failed / Unknown | 버전 미확인, Linux Desktop 설치 미발견 |

`systemd-run`, 실제 사용자 Manager Version 응답 및 X11/XWayland 연결이 통과했다. `wayland-info`는 해당 세션에 없어 Wayland는 Unknown이다. 호스트 진단은 임시 상태 디렉터리와 기존 관리 루트가 있으면 해당 루트의 읽기 전용 탐색을 사용한다.

### 격리 테스트와 2차 검증

| #12 완료 조건 | 검증 |
| --- | --- |
| 정상/부적합/외국 플랫폼 및 GUI 원인 구분 | 제품별 Linux fixture, ELF·PE·아키텍처·권한 오류, Windows npm·WSL·Remote CLI, GUI 실패·미확인, 미검증 후보 실행 0회 |
| 우선순위 및 앞선 후보 건너뛰기 | 관리/PATH/공식 순서, PATH 순서 변경, 부적합 뒤 정상, 모두 탈락, 관리 항목이 없을 때 외부 설치 |
| 관리 경계 및 외부 기준 | 내부 상대·중간 링크, 외부 이탈, 순환·끊긴 링크, 파일 유형·권한, 관리 루트 교체, 파일 선택 전과 런타임 검사 중 교체 |
| ID·그룹 조회와 수명 | 네 ID·두 그룹·의존성, 잘못된 입력, 차용 데이터와 복사한 경로, 워커에서 수집하고 소유 스레드에서 게시 |
| 설치 후 Ready 및 실행 결과 분리 | fixture 추가 후 같은 프로세스에서 Ready로 전환, 검증된 경로와 Ready 경로 분리, App은 성공한 백엔드 하나로 판정 |
| 재탐색 실패 및 복구 | 진행·실패 중 경로 차단, 이전 데이터 유지, 세대 증가, 중복 및 늦은 결과, `ENOMEM`·FD 고갈·부분 수집 실패, 재탐색 복구 |
| 자원 및 전체 회귀 | 자식 초과 출력·타임아웃·신호·회수, FD 반복 검사, sanitizer 및 기존 C·PTY |

2차 검증에서 최신 #12 본문과 댓글 14건, 원격 dev, 작업 목록과 전체 변경을 다시 대조했다. 실제 호스트 대조에서 공식 Codex JS의 Windows 분기 오분류, 설치된 Chrome 래퍼의 `exec -a` 처리, 정상 X11 응답의 초기 출력 한도 초과를 발견하고 수정했다. 경계 검토에서 런타임 대기 뒤의 실행 대상 재검증과 고정 로컬 사용자 버스 사용을 보강했다. 최적화 sanitizer 빌드에서 glibc의 fortified `readlink`가 기존 오류 주입 지점을 우회해, 경쟁 주입을 `fstat` 경계로 옮겼다. 수정 뒤 전체 회귀 및 sanitizer를 재실행했다.

## 독립 리뷰 반영

| 결함 | 실제 코드에서 확인한 문제 | 수정과 회귀 검증 |
| --- | --- | --- |
| P1-1 관리 후보 재탐색 | 관리 루트 검사 여부가 후보의 출처에만 의존했다. 같은 이름을 PATH로 검사하면 일반 파일 열기로 관리 링크를 따라갈 수 있었다. | `open_external_desktop()`이 장치·inode로 관리 루트 진입을 식별한다. 직접 PATH, 디렉터리 별칭, 실행 진입점 별칭을 모두 거절하고 독립적인 공식 외부 후보를 선택하는 테스트를 추가했다. |
| P1-2 VS Code 식별 | 기존 판정은 Desktop 리소스가 옆에 있으면 실행 가능한 일반 ELF를 허용했다. | `vscode_desktop_binary()`이 ELF `PT_LOAD`의 읽을 수 있는 파일 범위에서 Electron 퓨즈 버전·길이·값과 런타임 표식을 확인한다. 일반 ELF 및 파일 끝에 표식을 붙인 ELF를 거절하고, 매핑된 퓨즈 구조의 공식 deb·관리 tar 형태 fixture를 계속 선택한다. |
| P1-3 Chrome 래퍼 | 일부 문자열의 존재를 검사해 `HERE`가 다른 대상을 가리켜도 같은 디렉터리의 ELF를 검증 결과로 쓸 수 있었다. | `chrome_wrapper()`가 전체 명령 순서, 실제 래퍼 경로에 기반한 `HERE`, 마지막 형제 `chrome` 위임을 확인한다. 두 지원 형태, `HERE`가 다른 래퍼의 거절, 실제 Ubuntu 공식 래퍼의 선택을 확인했다. |
| P2-1 경로 일관성 | Node 검사가 최종 선택 경로 대조 이후 수행됐다. | `arg_registry_collect()`에서 Node를 포함한 런타임 검사 뒤 `selection_matches()`를 수행한다. 교체가 감지되면 해당 프로그램을 한 번 재탐색하고 새 Node 요건 및 전체 선택을 다시 확인한다. Node 검사 중 선택된 Desktop 파일을 바꾸는 fixture를 추가했다. |
| P2-2 Manager 조회 제한 | 메서드 호출 제한만 지정했으며, 연결·인증을 포함한 조회의 공통 마감 시간이 없었다. 실제 호스트를 지연시키는 검증은 수행하지 않았다. | `manager_state()`가 비동기 요청과 남은 시간만큼의 `sd_bus_wait()`를 사용한다. 1초 내 확인되지 않은 응답, 지연 또는 형식 오류는 Unknown이다. 대기가 지속되는 모의 흐름, 잘못된 응답, 서비스 부재, 정상 응답을 검증했다. |
| P2-3 xterm 설치·실행 | 미설치와 설치됐지만 실행 권한이 없는 경우가 동일한 검사 결과였다. | `command_state()`와 Registry 의존성 `presence`를 통해 `Absent/Failed`, `Present/Failed`, `Present/Passed`를 각각 검증했다. 실제 호스트는 `Absent/Failed`였다. |

두 번째 독립 리뷰에서 위 여섯 결함의 해결을 확인했다. 이번 자체 검증에서도 관리 별칭 차단, Desktop ELF 식별, Chrome 래퍼 판정, 런타임 조회 후 경로 대조, Manager 전체 마감 시간, xterm 설치·실행 구분의 회귀가 통과했다. #37의 공용 뷰, #15·#18의 설치 완료 후 재탐색, #17의 실행 직전 재검증 계약을 유지한다.

## 공식 VS Code Desktop 제품명 판정

- 원인 — 두 번째 독립 리뷰의 공식 VS Code 1.148.0 deb와 tar.gz는 `applicationName=code`, `nameShort=Code`, `nameLong=Visual Studio Code`였다. 기존 `inspect_vscode()`가 `nameShort=Visual Studio Code`만 검사해 두 배포본을 제품 메타데이터 단계에서 거절했다. 보관된 독립 검증 기록과 이번 수정 전 실측 결과가 일치했다.
- 변경 — `inspect_vscode()`는 실행 후보 이름 `code`와 `applicationName=code`를 확인한 다음 `nameLong`을 전체 제품 이름으로 사용한다. `nameLong`이 없을 때만 이전 형식의 `nameShort=Visual Studio Code`를 허용한다. 전체 이름이 다르거나 값이 `null`인 경우는 거절한다. 릴리스 버전에 관계없이 같은 기준을 적용한다. Desktop CLI 리소스, Electron ELF, PE·WSL·Server Remote CLI 판정은 기존 검사를 사용한다. [구현](../src/application_registry.c)
- Fixture — `test_vscode_product_metadata()`에서 공식 형태와 이전 형태를 deb형 `bin/code`로 발견하고 Desktop ELF 절대 경로와 Executable Passed를 확인했다. `test_managed()`는 같은 공식 형태를 `vscode/current/code`에서 검증한다. 누락·불일치·잘못된 타입의 메타데이터, Desktop CLI 리소스 누락, PE와 기존 일반 ELF·Electron 표식 덧붙이기·WSL·Remote CLI 거절도 확인했다. [Registry 테스트](../tests/test_application_registry.c)

### 실제 Microsoft 1.148.0 배포본

독립 리뷰에서 받은 아카이브를 재사용했다. 두 SHA-256은 Microsoft 안정 채널 버전 메타데이터의 `sha256hash`와 일치했다. `dpkg-deb -f`는 패키지 `code`, 버전 `1.148.0-1795526052`, 아키텍처 `amd64`를 반환했다. deb에서 `usr/share/code`를 추출하고 tar.gz는 별도 관리 루트에 풀었다. 두 아카이브의 파일과 링크는 Python `tarfile`의 `data` 필터를 적용해 임시 폴더에 배치했다. 관리 루트에서 `current`는 `VSCode-linux-x64`를 가리키는 상대 링크다. [deb 배포 메타데이터](https://update.code.visualstudio.com/api/versions/1.148.0/linux-deb-x64/stable), [tar.gz 배포 메타데이터](https://update.code.visualstudio.com/api/versions/1.148.0/linux-x64/stable)

| 파일 | 검증한 SHA-256 |
| --- | --- |
| amd64 deb | `da33c10565e17b83f93508a365222f31bba116ab5c9e7bef7f562783943fd513` |
| x64 tar.gz | `7acdaf01a1d7a27c55828156ec3fdbe75b8e0809070fecd10de022c4982a0f16` |

임시 경로 `/tmp/arg-vscode-1.148.0-check-tE3UZK`에서 수정 전후 같은 배치를 사용했다. deb는 `deb/usr/share/code/bin`을 진단 프로세스의 PATH로 지정하고 빈 관리 루트를 사용했다. tar.gz는 임시 `XDG_DATA_HOME`과 `/usr/bin:/bin`을 사용했다. 각 실행은 종료 코드 0으로 탐색 결과를 반환했고, Python 검사로 해당 후보 경로, 선택 출처, 버전, 실행 권한과 실제 ELF 절대 경로를 대조했다.

| 배포본 및 진입점 | 수정 전 Presence / Executable / Runtime | 수정 후 Presence / Executable / Runtime | 선택된 Desktop ELF |
| --- | --- | --- | --- |
| deb, PATH의 `deb/usr/share/code/bin/code` | Unknown / Failed / Unknown, 제품 식별 실패, 경로 없음 | Present / Passed / Passed, Ready | `deb/usr/share/code/code` |
| tar.gz, 관리의 `vscode/current/code` | Unknown / Failed / Unknown, 제품 식별 실패, 경로 없음 | Present / Passed / Passed, Ready | `managed/arg/apps/vscode/VSCode-linux-x64/code` |

두 배포본은 버전 1.148.0을 보고했다. 실제 사용자 Manager와 X11/XWayland 검사가 통과해 Ready 조건을 충족했다. 기본 호스트 진단에서 VS Code는 Windows/WSL 후보만 발견했다. Ready는 읽기 전용 탐색 결과다. VS Code 프로세스 실행, 설치, 인증은 테스트 범위에 포함하지 않았다.

### 최종 자체 대조

최신 #12 본문과 합의 댓글 14건이 구현 전후 동일했고, 원격 `dev`의 `bbe4348`을 기준으로 변경 파일 다섯 개와 공백 검사를 확인했다. 공식 배포본의 수정 전후 로그, 기존 여섯 결함의 회귀, PR #43을 포함한 전체 회귀와 문서 내용을 대조했다.

## 미검증 및 후속 연동

- 실제 Claude Code 설치는 호스트에서 발견하지 못해 fixture로 확인했다. 공식 VS Code deb와 tar.gz는 임시 배치에서 탐색을 확인했다. ARM64, 구형 CLI 배포 변형, Wayland 실제 성공은 실측 범위에 남는다. 정적 런타임 점검은 로더·인터프리터·Linux Node·세션 전제에 해당한다. 전이적 라이브러리의 실제 로딩, 인증, 창 표시, PID/scope, 가중치 적용과 생명주기는 실행 검증에서 확인한다.
- #15·#18 설치기는 배포 검증과 활성 `current` 링크의 원자적 게시를 마친 후 설치 완료를 알려야 한다. 설치 후 Registry의 새 Ready가 확인되는 순서로 Controller를 연결한다.
- #17은 VS Code의 Desktop ELF를 사용하고, 실행 시점의 경로·환경과 최신 세대를 재확인한다. Linux 배포의 `bin/code`는 `VSCODE_IPC_HOOK_CLI`에 따라 Remote CLI를 경유할 수 있으므로 Desktop 실행 경로와 구분한다. App에서 Wayland만 통과할 때 적용할 실제 argv 및 실행 백엔드 선택은 실행 모듈에서 연결한다.
- 실제 사용자 Manager의 인증 지연·무응답은 유도하지 않았다. 지연은 Registry 단위 테스트에서 검증했다. 이전 독립 검증에서 중단된 `independent.py` 및 관련 테스트는 실행하거나 변형하지 않았다.
