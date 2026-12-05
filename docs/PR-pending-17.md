# PR 변경 기록: Codex·Chrome 독립 실행과 PID 추적

## 관련 Issue

- 담당: [Issue #17](https://github.com/sys-arg/arg-ubuntu/issues/17)
- 완료된 필수 선행: [#10](https://github.com/sys-arg/arg-ubuntu/issues/10), [#14](https://github.com/sys-arg/arg-ubuntu/issues/14)
- 사용 계약: [#12 Registry](https://github.com/sys-arg/arg-ubuntu/issues/12), [#22 Controller](https://github.com/sys-arg/arg-ubuntu/issues/22)
- 후속 연동: [#20 App 재편입](https://github.com/sys-arg/arg-ubuntu/issues/20), [#21 생명주기](https://github.com/sys-arg/arg-ubuntu/issues/21)
- 범위 기준: [#46 발표용 MVP](https://github.com/sys-arg/arg-ubuntu/issues/46)

Chrome의 실제 scope 이탈을 확인했다. 재편입 및 재편입 이후의 Running 검증은 #20에서 수행한다. 이 PR은 #17의 실행 모듈을 제공하는 부분 구현이며, #17 전체 완료를 의미하지 않는다. Controller 제품 연결과 Stop 정책은 각각 #22와 #21의 범위다.

## 구현한 기능

### 실행 요청과 실제 실행 상태 분리

- 동작 — 최신 Registry generation과 Ready를 확인하고 절대 실행 경로·네이티브 대상 경로를 복사한다. 실행 직전 `arg_resource_prepare()`의 실제 적용 결과가 `ARG_OK`인 경우에만 fork한다. 정책 확인 사이 Registry 갱신이나 실행 파일 변경이 발생하면 요청을 거절한다.
- 사용 기술 — 기존 Registry·Resource Controller API, `stat`, `faccessat`, `getrandom`. 제품 식별은 Registry 결과를 사용한다.
- 핵심 코드 — [process_manager.c](../src/process_manager.c)의 `arg_process_launch()`, [process_manager.h](../include/process_manager.h).

### 독립 터미널과 App 프로필

- 동작 — Codex는 독립 xterm, Chrome은 인스턴스별 새 프로필로 실행한다. 부모의 PATH·현재 디렉터리·GUI 환경을 유지한다. 셸 명령 문자열을 만들지 않고 고정 실행 파일과 인자 배열을 전달한다.
- 사용 기술 — `systemd-run --user --scope`, `fork`, `setsid`, `execve`, `pipe2`, `socketpair`. 고유 scope는 Agent/App slice를 사용하고, 중립적인 scope `CPUWeight=100`으로 CPU 컨트롤러를 활성화한다. 그룹 간 정책은 기존 #14가 담당한다.
- 핵심 코드 — [process_manager.c](../src/process_manager.c)의 `pm_spawn()`, `arg_process_launch()`.
- 동작 — 소유권과 비공개 권한이 확인된 runtime 디렉터리 아래에 Chrome 프로필을 만든다. 기존 프로필을 사용하지 않으며, release는 빈 디렉터리만 제거한다. 내용이 있는 프로필의 안전한 정리는 #21에서 담당한다.
- 사용 기술 — `openat`, `mkdirat`, `O_NOFOLLOW`, `unlinkat`.
- 핵심 코드 — [session_manager.c](../src/session_manager.c)의 `arg_session_create()`, `arg_session_release()`.

### PID·소유권·cgroup 확인과 오류 전달

- 동작 — 실행 요청 수락은 `ARG_OK`와 인스턴스 ID 반환으로 표시한다. 실제 Running은 네이티브 실행 파일, PID/start time, UID, 실행 계통, ARG scope 동일성 및 실제 cgroup 소속이 확인된 뒤 게시한다. 이미 확인한 메인 프로세스를 다른 PID/start time으로 대체하지 않는다.
- 사용 기술 — `/proc/<pid>/stat`, `status`, `exe`, `cmdline`, `cgroup`, 기존 Cgroup Manager의 소유권 확인·샘플 API. 프로세스 조회 실패는 종료 증거로 사용하지 않는다.
- 핵심 코드 — [session_manager.c](../src/session_manager.c)의 `arg_session_inspect()`, [process_manager.c](../src/process_manager.c)의 `pm_native()`, `pm_observe()`.
- 동작 — 실측에서 확인한 Chrome의 단일 문자열 process title도 처리한다. ARG가 전달한 메인 프로세스 인자 전체와 일치할 때만 인정하며 `--type=renderer` 등 자식 프로세스는 제외한다.
- 핵심 코드 — [process_manager.c](../src/process_manager.c)의 `pm_chrome_main()`.
- 동작 — Chrome 이탈 증거를 확인하면 PID/start time·현재 cgroup을 제공하고 Unknown을 유지한다. 직접 자식 또는 ARG scope에 남은 프로세스의 조상 관계에서 검증한 메인 프로세스만 후보로 사용한다. PID 이동은 수행하지 않는다. 근거가 없거나 조회가 실패하면 이탈을 확정하지 않는다.
- 핵심 코드 — [process_manager.c](../src/process_manager.c)의 `pm_escaped_ancestor()`, `pm_observe()`.
- 동작 — `fork`·`setsid`·`exec`·Unit·동일성 오류와 직접 자식의 회수 결과를 구분한다. 본 모듈만 자신이 생성한 직접 자식 PID에 `waitpid(..., WNOHANG)`을 호출한다. destroy는 살아 있는 자식이나 점유 가능 scope가 있으면 `ARG_BUSY`를 반환하고 프로세스를 종료하지 않는다.
- 핵심 코드 — [process_manager.c](../src/process_manager.c)의 `pm_child_fail()`, `pm_reap()`, `arg_process_destroy()`.

## 주요 변경 사항

- [process_manager.h](../include/process_manager.h), [process_manager.c](../src/process_manager.c): Codex·Chrome 실행 및 복사된 상태 조회 API.
- [session_manager.h](../include/session_manager.h), [session_manager.c](../src/session_manager.c): 프로필 생성과 읽기 전용 프로세스 관찰.
- [test_program_launch.c](../tests/test_program_launch.c), [tests/Makefile](../tests/Makefile): 실제 fork/exec·procfs와 Registry·정책·scope 대체 구현을 사용한 C 테스트.
- [verify_program_launch.c](../tests/verify_program_launch.c): 명시적으로만 실행하는 Ubuntu 일반 사용자 GUI 검증 도구. 기존 ARG 프로세스가 있으면 중단한다. 확인된 자체 scope와 실행 계통만 정리하며 외부 데스크톱 Unit을 중지하지 않는다.
- 기존 공용 타입·Registry·Cgroup Manager·Resource Controller와 루트 Makefile은 변경하지 않는다. 새 라이브러리 의존성은 없다.

## Controller·생명주기 연동 계약

- 기존 Controller 백엔드 워커에서 Registry, 공유 `ArgCgroupManager`, `ArgResourceController`와 본 모듈을 직렬로 호출한다. 별도 스레드나 D-Bus Manager를 생성하지 않는다. 소유권 description은 공유 Manager의 `arg_cgroup_description()`을 사용한다.
- `arg_process_create()`로 생성하고 `arg_process_launch(manager, registry, program, generation, &id, &error)`로 요청한다. 현재 MVP는 `codex`, `chrome`만 지원한다. 나머지는 `ARG_UNSUPPORTED`다.
- `arg_process_poll()` 후 `get()` 또는 `find()`로 `ArgProcessInfo` 전체 복사본을 읽는다. `stage`, `result`, `system_errno`, `cgroup_error`, PID/start time, scope generation, 자식 회수 상태를 UI 상태에 반영한다.
- `scope_confirmed`와 `owned_and_populated`는 확인된 scope 측정을 위한 정보다. 메인 PID가 Unknown이어도 측정 가능한 scope는 유지한다. `scope_escaped`는 정상 관리 성공이 아니다. #20은 이동 직전 PID/start time, 소유권 및 양쪽 Unit을 다시 확인해야 한다.
- Registry 탐색부터 launch까지 PATH·GUI 환경·현재 디렉터리를 유지한다. TUI submit/pump에서 위 I/O를 직접 실행하지 않는다. 별도 `waitpid(-1)` 처리기를 설치하지 않는다.
- #21은 공유 Manager의 소유권 확인 종료 API를 사용한 뒤 본 모듈을 poll하여 회수를 완료한다. 선택 Stop, Stop All, Keep Programs 및 복구 정책은 이번 PR에 포함하지 않는다.

## 검증 결과

### Ubuntu 빌드·자동 테스트

Ubuntu 24.04.5 ARM64 컨테이너, GCC 13, 일반 사용자에서 실행했다. 테스트의 scope 대체 구현은 실제 User Manager·GUI 성공의 근거로 사용하지 않았다.

저장소 루트에서 실행:

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean
make CFLAGS='-std=c11 -Wall -Wextra -Werror'
make -f tests/Makefile test
make -f tests/Makefile tests/.build/verify_program_launch
```

- 클린 빌드 성공. C 테스트 실행 파일 12개와 Python PTY 테스트 24개 통과.
- 최신 Ready/generation, 정책 Pending, 실행 직전 갱신·권한 변경, fork/setsid/exec/runner 오류, 독립 세션, 프로필 격리, scope 소유권·샘플 실패, 메인 PID 동일성, 외부 동일 실행 파일 배제, 직접/래퍼 경유 App 이탈 상태를 확인했다. 실제 procfs에 process title을 공백 연결 형태로 재현해 Chrome 메인 PID 인정과 renderer 제외도 검증했다.
- 자연 종료와 직접 자식 회수, 활성 인스턴스 destroy 거절, FD 누수·좀비 부재를 확인했다.
- 새 C 테스트에 AddressSanitizer·UndefinedBehaviorSanitizer·LeakSanitizer를 적용해 통과했다. 새 제품 소스 두 파일은 GCC `-fanalyzer -Werror`를 통과했다.

추가 분석 명령:

```bash
gcc -std=c11 -Wall -Wextra -Werror -g -O1 -fno-omit-frame-pointer \
  -fno-pie -no-pie -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Iinclude tests/test_program_launch.c \
  -Wl,--wrap=stat,--wrap=faccessat,--wrap=execve,--wrap=fork,--wrap=setsid \
  -o /tmp/arg17-test-sanitized
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  /tmp/arg17-test-sanitized
gcc -std=c11 -Wall -Wextra -Werror -fanalyzer -Iinclude \
  -c src/process_manager.c -o /tmp/arg17-process.o
gcc -std=c11 -Wall -Wextra -Werror -fanalyzer -Iinclude \
  -c src/session_manager.c -o /tmp/arg17-session.o
git diff --check
```

### Ubuntu 일반 사용자 실측

Ubuntu 24.04.4 ARM64 VM의 실제 systemd User Manager·cgroup v2와 인증된 비공개 Xvfb 화면에서 순차 실행했다. 사용자가 승인한 xterm·공식 Chrome ARM64 deb·공식 Codex 설치를 사용했다. Chrome은 158.0.8127.107, Codex는 공식 설치 도구의 0.174.0이다. 검증 도구 전송은 지정 VM만 수신하도록 제한하고 수신 직후 서버를 종료했다.

VM의 작업 디렉터리에서 실행한 명령 형태:

```bash
./verify codex 15
./verify chrome 15
systemctl --user show "$scope" --no-pager \
  -p Description -p ControlGroup -p ActiveState
cat "/proc/$main_pid/cgroup"
xwininfo -root -tree
xwininfo -id "$window_id" -stats
cat "/sys/fs/cgroup$control_group/cpu.stat"
systemctl --user list-units 'arg-*.scope' --no-pager --no-legend
```

| 항목 | 실제 관찰 및 판정 |
| --- | --- |
| Codex 실행 | Registry Ready, 독립 xterm, 실제 네이티브 메인 PID 확인 후 `RUNNING_VERIFIED`. 검증 도구 종료 코드 0 |
| 터미널 분리 | SSH 터미널 `/dev/pts/0`, Codex stdin `/dev/pts/1`. `ARG Codex` xterm 창 484×316, `IsViewable` |
| Codex cgroup | `systemctl ControlGroup`과 메인 PID의 `/proc/.../cgroup`이 `arg-agent.slice/arg-codex-<id>.scope`로 일치. 소유권 description 확인 |
| 자원 집계 | 해당 scope의 `cpu.stat usage_usec=1469673`, Agent/App slice의 실제 `cpu.weight=100/100` 확인 |
| Chrome 창 | 별도 신규 프로필의 `about:blank - Google Chrome` 창 1050×780 표시 확인 |
| Chrome cgroup | 최초 ARG scope 소속에서 Running을 관찰했으나, 지속 관찰 중 메인 프로세스가 `app.slice/app-com.google.Chrome-<pid>.scope`로 이탈. 이후 Unknown으로 전환하고 `SCOPE_ESCAPED` 증거 제공. ARG scope에는 일부 자식이 남음 |
| 종료·회수 | 검증 도구가 소유 scope를 정리하고 직접 자식 회수 완료를 기록. 검증 후 ARG scope 잔여 여부 확인 |

최종 Codex 재실행은 15초간 실제 Running을 유지했다. 메인 PID `30889`, start time `2629417`과 ARG Agent scope를 확인했으며 종료 코드 0, 직접 자식 회수 및 정리 완료를 기록했다. 최종 Chrome 실측은 PID `30678`, start time `2626330`을 기록했으며, 이탈 후 `ARG_LAUNCH_SCOPE/EXDEV`, `main_pid_confirmed=false`와 외부 cgroup을 제공했다. 해당 실행 계통의 메인 PID를 pidfd로 재확인해 테스트 정리 후 직접 자식 회수를 완료했다. 외부 데스크톱 Unit에는 Stop을 요청하지 않았다.

최종 실측 도구 SHA-256은 `a339ee8d5a3d0609a79e07a0af3772bb9652c6578dd4e8047eb7ccb8323d9130`이다. 최초 Running만 확인하는 짧은 실행과 구분해, 최종 도구는 관찰 기간에 상태가 불확실해지거나 이탈하면 성공을 반환하지 않는다. Chrome의 종료 코드 1은 최종 ARG 그룹 실행 조건을 충족하지 못했다는 결과이며 성공으로 기록하지 않는다.

최종 실측 후 ARG scope 목록이 비었고 위 메인 PID·직접 자식이 사라졌음을 확인했다. 검증용 Xvfb도 UID·실행 파일·인자·start time을 확인한 뒤 pidfd로 종료했다.

### 남은 구현·검증

- #20에서 Chrome 재편입과 재편입 후 실제 메인 PID/cgroup·ARG scope 자원 집계를 검증해야 한다. 이 환경에서 App의 ARG 그룹 실행 완료 조건은 아직 충족하지 못했다.
- #22의 실제 Controller–TUI Run 및 #21의 자연 종료·선택 Stop·Stop All 연동은 별도 통합 검증이 필요하다. 이 PR의 호출형 검증 도구 실행 결과를 제품 TUI 인수 완료로 해석하지 않는다.
- Wayland·WSLg 및 Codex·Chrome 이외 프로그램은 이번 MVP 실행 범위에 포함하지 않았다.
