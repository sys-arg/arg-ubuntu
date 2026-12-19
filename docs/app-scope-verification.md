# App scope 재편입 구현과 검증

## 관련 Issue와 구현 범위

- 담당: [Issue #20](https://github.com/sys-arg/arg-ubuntu/issues/20), 발표 범위: [Issue #46](https://github.com/sys-arg/arg-ubuntu/issues/46).
- 기준 `dev`: `3340716fe1082f698357d6051c6af4fadcfc51aa`. 필수 선행 [Issue #10](https://github.com/sys-arg/arg-ubuntu/issues/10)의 Closed·Completed 상태를 확인했다.
- 이번 범위는 발표 대상 Chrome의 native main PID가 ARG의 회수하지 않은 직접 자식인 경우다. 그 PID가 같은 User Manager의 `app.slice/app-com.google.Chrome-<PID>.scope`로 이동하면 원래 ARG scope로 재편입한다.
- Chrome·VS Code 전체 실행 환경, 직접 자식이 아닌 PID, 반복 재시도 및 다양한 Portal 환경은 후속 범위다. 지원하지 않는 대상은 성공으로 표시하지 않는다. 따라서 #20 전체 완료를 의미하지 않는다.

## 동작과 연동 계약

- [app_scope.h](../include/app_scope.h)의 `arg_app_scope_reconcile()`은 실행 모듈과 같은 직렬 백엔드 작업자에서 기존 Cgroup Manager를 빌려 사용한다. 별도 스레드, Manager 또는 자식 회수자를 만들지 않는다.
- tracker는 최신 인스턴스 레코드를 메모리에서 복사한다. ID, 상태, scope 세대, PID/start time, native 실행 파일의 device/inode 및 직접 자식의 미회수 상태를 전달한다. 사용자 입력의 PID나 경로를 tracker로 사용하면 안 된다.
- [app_scope.c](../src/app_scope.c)는 `/proc`, `pidfd_open()`과 `poll()`로 프로세스 동일성과 생존 여부를 확인한다. 이동 직전에 tracker와 PID를 다시 확인하며, 호출 중 직접 자식을 회수하지 않는 계약으로 숫자 PID 재사용을 막는다.
- 목적지의 ARG 소유권, Unit InvocationID, cgroup device/inode, 활성 상태 및 비위임 상태를 확인한다. 원래 desktop Unit은 조회만 하고 속성 변경이나 Stop 요청을 보내지 않는다.
- [cgroup_manager.c](../src/cgroup_manager.c)의 비공개 `arg_cgroup_attach_one()`은 두 Unit을 재확인하고 목적지 디렉터리를 고정한 뒤 기존 일반 사용자 권한으로 `cgroup.procs`에 확인한 PID 하나를 한 번 쓴다. 권한·위임 설정 변경과 관리자 권한 재시도는 없다. #10의 공개 API는 변경하지 않는다.
- 부분 쓰기나 `EINTR`을 무조건 재전송하지 않는다. 실제 소속을 다시 읽으며, 이미 편입된 PID에는 이동 요청을 보내지 않는다.
- `ArgAppScopeReport`는 요청 수락과 실제 소속 확인을 구분한다. `cgroup.procs`, `cgroup.events`, `/proc/<pid>/cgroup` 및 Unit 동일성이 확인돼야 `ARG_OK`·Running을 반환한다. 실패나 불확실성은 Unknown과 단계·오류 정보를 반환한다.
- Controller/생명주기 모듈은 이 결과를 받은 뒤 실행 모듈을 poll해 전체 실행 상태를 갱신한다. 실제 Controller–TUI 통합은 이번 검증에 포함하지 않았다.

## 전송 방식 선택

Ubuntu VM의 systemd 255에서 D-Bus `AttachProcessesToUnit`은 `Delegate=no`인 ARG scope에 대해 `EINVAL: Process migration not available on non-delegated units`를 반환했다. 기존 실행 계약을 유지하기 위해 위임 설정을 바꾸지 않고 커널의 `cgroup.procs` 인터페이스를 사용했다.

이 쓰기도 기존 사용자 권한 검사를 받는다. 접근이 거부되면 Unknown을 반환하며 권한을 조정하지 않는다. 참고: [systemd 255 D-Bus 문서](https://www.freedesktop.org/software/systemd/man/255/org.freedesktop.systemd1.html), [cgroup v2 프로세스 이동과 위임 규칙](https://docs.kernel.org/admin-guide/cgroup-v2.html).

## 자동 검증

Ubuntu 24.04.5 ARM64 컨테이너의 일반 사용자와 GCC 13에서 수행했다. macOS 호스트의 테스트를 Ubuntu 실측으로 계산하지 않았다.

기준 `dev`에 이번 변경을 적용한 임시 디렉터리에서 다음 검사를 통과했다.

```sh
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean
make CFLAGS='-std=c11 -Wall -Wextra -Werror'
make -f tests/Makefile test CFLAGS='-std=c11 -Wall -Wextra -Werror'
```

- C 테스트 실행 파일 12개와 Python PTY 테스트 24개 통과.
- `test_app_scope`의 AddressSanitizer·UndefinedBehaviorSanitizer·누수 검사 통과.
- `src/app_scope.c`와 수정한 `src/cgroup_manager.c`의 GCC `-fanalyzer -Werror` 검사 통과.
- 정상 이동, 이미 편입된 경우, 수락됐지만 효과가 없는 요청, 불확실한 쓰기, 권한 거부, tracker/PID/Unit 변경, 조회 실패 및 종료한 PID의 이동 거부를 확인했다.
- 비공개 이동 함수는 테스트용 파일과 D-Bus fixture로 검증했다. PID 한 개의 단일 쓰기, 짧은 쓰기·`EINTR`·`EPERM`, 쓰기 직전 guard, 접근 불가·심볼릭 링크 거부와 전송 전 D-Bus 타임아웃을 확인했다. 이 오류 주입 테스트를 실제 커널 오류 실측으로 간주하지 않는다.
- [PR #50](https://github.com/sys-arg/arg-ubuntu/pull/50)의 #17 커밋 `3754bd5fd4e808efca04fa3c6aebf430286f26d6`에 이번 변경을 적용한 별도 통합 디렉터리에서도 제품 빌드, C 테스트 실행 파일 13개와 PTY 테스트 24개를 통과했다. 마지막에 추가한 종료 PID 검사도 이 통합 디렉터리에서 다시 통과했다.

## Ubuntu VM 실제 재편입

2026년 12월 5일 Ubuntu 24.04.4 ARM64, systemd 255, cgroup v2, 일반 사용자 세션에서 수행했다. 공식 Chrome `158.0.8127.107`과 인증된 Xvfb 가상 화면을 사용했다. 실제 모듈로 실행·이동·조회했으며 테스트 대체 구현은 사용하지 않았다.

[verify_app_scope.c](https://github.com/sys-arg/arg-ubuntu/blob/cb4d3b5cac1edb976bb855b390bd2ee177af6de4/tests/verify_app_scope.c)는 #17 소스가 있는 별도 통합 디렉터리에서만 빌드하는 선택 실행 도구다. 기본 자동 테스트나 제품 실행에는 포함되지 않는다.

```sh
make -f tests/Makefile tests/.build/verify_app_scope
```

VM에 전달한 실행 파일의 SHA-256은 다음과 같으며 수신 후 일치를 확인했다.

```text
7f385953302e4fe195274fa881cca87d87fb2fd13618fd72f6f82feef8370451
```

첫 번째 정상 실측에서 Chrome PID `34476`이 자체 desktop scope로 이탈한 뒤 재편입됐다.

```text
BEFORE state=0 escaped=1 pid=34476 start=4060667
REPAIR result=0 stage=0 errno=0 sent=1 accepted=1 verified=1
RECHECK verified=1 sent=0
FINAL_RUN verified=1 main=34476
CLEANUP complete=1 child_reaped=1
EXIT 0
```

- `systemctl --user show`의 `ControlGroup`과 `/proc/34476/cgroup`이 원래 ARG scope 경로로 일치했다.
- 메인 PID를 포함한 PID 17개가 해당 `cgroup.procs`에서 확인됐다. `cgroup.events`의 `populated`는 1이었다.
- `cpu.weight=100`, `cpu.stat`의 `usage_usec=1212354`를 읽었다. 이 값은 소속과 자원 집계 확인이며 성능 비교 결과가 아니다.
- 재편입 후 #17의 실제 poll 결과가 15초 동안 Running을 유지했고 추가 이동 없이 재확인됐다.

두 번째 실측에서도 PID `35815`, start time `4069522`의 실제 이탈·재편입과 15초 유지·추가 전송 없는 재확인·정상 정리가 성공했다. systemd와 `/proc`의 경로 일치, 메인 PID를 포함한 17개 PID, `cpu.stat`의 `usage_usec=840079`를 확인했다. Chrome의 `about:blank` 창은 `1050x780`, `Map State: IsViewable`이었다.

VM 원본 기록은 `/tmp/arg-issue20-vm/m-first.log`, `m-firstlaunch.log`, `m-evidence.log`, `m.log`에 남겼다. `measure.py`는 실행 중 systemd·`/proc`·cgroup 파일과 `xwininfo`를 읽어 기록한 검증 보조 스크립트다.

## 환경 문제와 정리

정상 실측 전 `/run/user/1000`이 가득 차 Chrome의 프로필 오류가 발생했다. 이 상태에서 이탈하지 않은 실행 결과는 실제 재편입 성공 근거에서 제외했다.

사용자 승인 후 기존 #17·#20 검증용 프로필 중 알려진 ID만 대상으로 디렉터리 소유권과 링크 여부, 같은 사용자 프로세스의 사용 여부를 재확인했다. 미사용 프로필 5개를 정리해 약 215MiB를 확보한 뒤 위 정상 실측을 진행했다. 두 정상 실측의 프로필 2개도 종료 후 같은 검사를 거쳐 정리했다. 일반 Chrome 프로필과 사용자 문서는 대상에 포함하지 않았다.

도구가 생성한 Chrome은 ARG 소유 scope를 통해 종료했고 직접 자식이 회수됐음을 확인했다. 검증용 Xvfb는 UID·실행 파일·인자·start time을 대조하고 pidfd로 종료했다. 마지막에 실행 중인 `arg-*.scope`가 없고 Xvfb PID가 사라졌으며 사용자 임시 공간이 약 216MiB 남았음을 확인했다. 전송 서버는 파일 수신 직후 종료했다.

## 남은 범위

- 실제 Controller–TUI와 생명주기 모듈에서 tracker 어댑터 및 호출 흐름을 연결하는 제품 통합.
- VS Code, 다른 Chrome 실행 방식·Portal 환경 및 직접 자식이 아닌 PID 지원.
- 반복 재시도와 추가 오류 상황의 실제 환경 회귀 검증.
- 통합된 제품의 CPUWeight 정책 비교 및 성능 측정은 #24 범위다.

이번 결과는 Chrome MVP 백엔드와 #17 통합 도구의 실제 재편입 검증 완료를 의미한다. 전체 #20 또는 전체 제품 인수 검증 완료로 표시하지 않는다.

## PR 제출 전 최신 dev 회귀 검증

PR 준비 시 `dev`가 `5a534bdbfa60bbd25b14bd7f391973a0f56d5173`으로 갱신돼 이를 병합했다. `src/cgroup_manager_internal.h`의 충돌은 #20의 이동 함수와 dev의 기존 조회 함수 선언을 모두 보존해 해결했다. 최신 dev 기준 제품·테스트 코드 차이는 #20 범위만 포함한다.

Ubuntu 일반 사용자의 별도 임시 디렉터리에서 위 빌드·전체 테스트 명령을 다시 실행해 C 테스트 실행 파일 13개와 PTY 테스트 24개가 통과했다. 다음 sanitizer와 정적 분석도 통과했다.

```sh
gcc -Iinclude -std=c11 -Wall -Wextra -Werror -fanalyzer \
    -c src/app_scope.c -o tests/.build/analyzer-app-scope.o
gcc -Iinclude $(pkg-config --cflags libsystemd) \
    -std=c11 -Wall -Wextra -Werror -fanalyzer \
    -c src/cgroup_manager.c -o tests/.build/analyzer-cgroup.o
gcc -Iinclude -std=c11 -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-omit-frame-pointer -g \
    tests/test_app_scope.c -Wl,--wrap=open,--wrap=syscall \
    -o tests/.build/test_app_scope_san
ASAN_OPTIONS=detect_leaks=1 ./tests/.build/test_app_scope_san
```

이 병합 이후 VM 실측은 다시 실행하지 않았다. 앞의 VM 결과는 최초 기준 dev와 명시한 #17 커밋에 #20 코드를 조합한 실행 파일의 결과이며, 최신 Controller–TUI 제품 통합의 실측 결과가 아니다.
