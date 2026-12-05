# Controller Registry 워커 통합

## 관련 Issue

- [#22 Controller 이벤트 루프와 UI·백엔드 통합](https://github.com/sys-arg/arg-ubuntu/issues/22)
- [#12 Application Registry](https://github.com/sys-arg/arg-ubuntu/issues/12) · [Registry–Controller 연동 합의](https://github.com/sys-arg/arg-ubuntu/issues/12#issuecomment-7375973123)
- [#37 Controller–TUI 공개 계약](https://github.com/sys-arg/arg-ubuntu/issues/37) · [#46 MVP 우선순위](https://github.com/sys-arg/arg-ubuntu/issues/46)

## 작업 기준

- 작업 브랜치는 `feature/22-registry-worker`다. 기준 HEAD, 로컬 `origin/dev`, GitHub에서 조회한 최신 `dev`는 모두 `f6132c95dc60eddf78af3c3e424467247574eb7e`다. [dev 기준 커밋](https://github.com/sys-arg/arg-ubuntu/commit/f6132c95dc60eddf78af3c3e424467247574eb7e)
- #48은 위 커밋으로 Squash merge됐다. 승인된 #48 HEAD `2d12e1b6489e56733fffb90f20ebe6544c5f705d`와 기준 `dev`의 Git Tree는 `d962e50d59b4cd139dfc3f339aac950deacecb0f`로 일치한다. [PR #48](https://github.com/sys-arg/arg-ubuntu/pull/48)
- 기존 Registry 통합 커밋 `52e92dd6d39ffb63f83dcd46376313da8636141d`의 변경분을 `cherry-pick --no-commit`으로 적용한 상태에서 재검증했다. 기존 커밋의 제품·테스트 파일 세 개와 현재 파일의 내용이 일치한다. 이번 재검증에서 갱신한 파일은 이 변경 기록이다.
- #22의 필수 선행 #10·#11·#14·#16·#19·#37과 병렬 연동 대상 #12는 GitHub에서 모두 Closed/Completed 상태를 확인했다. [Issue #22](https://github.com/sys-arg/arg-ubuntu/issues/22)

## 구현한 기능

### 초기 비동기 탐색과 워커 소유권

- 첫 CPUWeight 준비 결과를 게시한 뒤 `WORK_SCAN`을 한 번 등록한다. 준비 결과가 Pending이어도 탐색을 진행한다. 탐색 중 Weight와 Stop All은 Busy를 반환하고 TUI 입력, Resize와 Monitor는 계속 처리된다.
- 기존 pthread 워커가 같은 작업 슬롯에서 Registry의 생성, begin, collect, publish, 조회와 파괴를 직렬로 수행한다. 수집이 실패해도 시작된 스캔은 publish로 회수한다. Worker join이 끝난 뒤 메인 스레드가 State I/O와 Controller 잠금을 해제한다.
- 핵심 코드는 `scan_registry()`, `backend()`, `pump()`, `arg_controller_destroy()`다. [src/controller.c](../src/controller.c)

### 최신 Registry 결과와 TUI Ready 게시

- 정상 publish 후 `CURRENT`, `ARG_OK`, 0이 아닌 `generation`, `generation == attempt`를 확인한다. `arg_registry_current_view()`에서 Presence·Executable·Runtime을 읽는다. Present/Passed/Passed인 프로그램은 `arg_registry_ready_path()`에서 현재 절대 경로를 확인한 뒤 Ready로 게시한다. 탐색 실패나 generation 불일치에서는 프로그램과 xterm 상태를 Unknown으로 게시한다.
- 상태와 진단 문자열을 포인터 없는 Completion으로 전달한다. 메인 스레드가 Controller 소유 메모리로 복사하고 TUI revision과 Activity Log를 갱신한다. Setup 뷰에는 xterm의 설치 여부와 사용 가능성 진단을 게시하고 설치 선택은 비활성화한다.
- 핵심 코드는 `copy_registry_program()`, `copy_registry_xterm()`, `publish_registry_scan()`이다. [src/controller.c](../src/controller.c)

## 주요 변경 사항

- 제품 Controller에서 기존 `ArgTuiSnapshot` 계약으로 Registry 결과를 전달한다. 유효한 Run 및 자동 설치 요청의 반환값은 `ARG_UNSUPPORTED`다. [src/controller.c](../src/controller.c)
- Controller 집중 테스트는 초기 Unknown, 탐색 지연, 워커 소유권, 완료 및 오류 게시, 이전 generation 차단, 복사된 진단, xterm, 종료 시 스캔 회수를 확인한다. [tests/test_controller.c](../tests/test_controller.c) · [tests/Makefile](../tests/Makefile)
- #48 리뷰에서 수정한 미확정 mutation 차단, 읽기 전용 준비 오류 후 Stop All, 관리 계층 부재 확인, 설치 입력 검증을 보존했다. CPUWeight v1·v2 기록, 재시작 복구와 미전송 기록 삭제 재시도는 기준 `dev`의 모듈과 테스트를 사용한다. [PR #48 변경 기록](PR48.md)
- PR #50과 로컬 Process Manager 모의 통합 변경은 이번 PR 범위에서 제외한다. [PR #50](https://github.com/sys-arg/arg-ubuntu/pull/50)

## 이번 재검증

Ubuntu 24.04.4 LTS WSL2 x86-64 일반 사용자 환경에서 검증했다. 커널은 6.18.58.1, GCC는 13.3.0, GNU Make는 4.3, Python은 3.12.3, libsystemd는 255다. State I/O 회귀와 sanitizer 실행, 격리 PTY 검증은 샌드박스의 파일 접근 제한 및 LeakSanitizer 실행 오류를 확인한 뒤 샌드박스 밖에서 수행했다.

저장소 루트에서 아래 명령을 실행했다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean && make
./arg --help
make -f tests/Makefile clean
make -f tests/Makefile test
tests/.build/test_controller
tests/.build/test_application_registry
ARG_POLICY_REVIEW_CASE=5 tests/.build/test_arg_policy
ARG_POLICY_REVIEW_CASE=6 tests/.build/test_arg_policy
git diff --check
git diff --cached --check
```

- 의존성 확인, 경고 없는 클린 빌드와 `--help`, C 테스트 실행 파일 12개와 Python PTY 테스트 24개가 통과했다.
- Controller·Registry 집중 회귀에서 스캔 생성·시작·수집·게시·조회 오류, 세대 불일치, 종료 단계별 워커 정리와 Run·설치 요청 거절을 확인했다. #48 정책 집중 회귀에서는 미전송 기록의 목표값 관측 없는 삭제 재시도, 재시작 후 v2 복구, 표식 저장 실패 뒤 v1 보호를 확인했다.
- 기존 Registry 테스트 fixture와 제품 Registry·Controller·ncurses를 연결한 임시 PTY에서 수집 대기 중 `Unavailable`과 Resize를 확인했다. 수집 재개 뒤 추가 입력 없이 Agent 화면에 Codex Ready가 표시됐고 App 화면에서 Chrome Ready를 확인했다. 두 Run 요청은 `Unsupported`로 표시됐다. 격리 종료 뒤 터미널 속성이 복원됐다. 설치본과 사용자 Manager·GUI 진단, CPUWeight·cgroup 응답은 테스트용으로 대체했다.
- `src/controller.c`와 `tests/test_controller.c`를 `gcc -std=c11 -Wall -Wextra -Werror -fanalyzer -Iinclude -pthread -c`로 분석했다. Controller·Registry 집중 테스트와 링크 객체를 임시 디렉터리에서 `-fsanitize=address,undefined -fno-sanitize-recover=all`로 재빌드했다. `ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1`로 실행한 두 테스트에서 ASan·UBSan·LeakSanitizer 오류는 없었다.
- 테스트 뒤 최신 #22 본문과 `dev`를 다시 조회했다. #22의 정상·오류 동작과 이번 부분 통합 범위를 제품 diff 및 회귀 결과에 대조했다. 변경 파일 네 개와 작업 트리·스테이징의 Git 공백 검사를 확인했다.

## 기존 검증과 후속 범위

- `52e92dd`의 기존 검증 기록에는 Ubuntu 24.04.4 LTS WSL2 일반 사용자 환경에서 수행한 호스트 Registry 진단과 계측 제품 PTY 검증이 있다. Codex CLI·Claude Code·Chrome·VS Code가 Ready였고 xterm은 Present/Passed였다. 실제 탐색 결과가 Codex·Chrome Ready로 게시되고 두 Run 요청이 Unsupported로 거절되는 것을 확인했다. 이번 재검증은 위의 격리 PTY 결과를 사용했다.
- 실제 Agent·App Run과 GUI 창 실행은 이번 재검증 범위에서 제외했다. 실제 PID와 ARG cgroup 소속, 실행 중 자원 집계, 자연 종료·선택 Stop·프로그램이 있는 Stop All, Chrome scope 재편입은 후속 통합에서 검증한다. [#17 실행](https://github.com/sys-arg/arg-ubuntu/issues/17) · [#20 Chrome scope 재편입](https://github.com/sys-arg/arg-ubuntu/issues/20) · [#21 생명주기 및 안전한 종료](https://github.com/sys-arg/arg-ubuntu/issues/21) · [#22 연동 논의](https://github.com/sys-arg/arg-ubuntu/issues/22#issuecomment-7436134500)
