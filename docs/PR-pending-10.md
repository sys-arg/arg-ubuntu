# systemd User Manager와 cgroup v2 제어 기반

## 관련 Issue

- [Issue #10](https://github.com/sys-arg/arg-ubuntu/issues/10)
- 필수 선행 [Issue #9](https://github.com/sys-arg/arg-ubuntu/issues/9)의 완료 상태와 공용 [ArgWeights](../include/arg_types.h)를 확인했다.

## 구현한 기능

### 사용자 세션과 관리 slice

- 동작 — cgroup v2 마운트, CPU controller 제공·활성화와 Controller의 소속 경계를 확인하고 User Manager에 연결한다. 부모 arg.slice와 형제 arg-agent.slice, arg-app.slice를 생성한다.
- 사용 기술 — /proc/self/mountinfo, fstatfs, sd_bus_open_user, User Manager의 ControlGroup 및 서비스 소유 UID 조회를 사용한다. StartTransientUnit의 CPUWeight variant는 D-Bus uint64인 t로 전달한다.
- 핵심 코드 — [cgroup_manager.c](../src/cgroup_manager.c)의 arg_cgroup_open(), controller_outside(), arg_cgroup_ensure_slices(), create_slice().
- API 결정 — 소유자 식별자는 호출자가 저장하고 재사용한다. 부모 slice와 두 그룹의 초기 가중치는 모두 호출자가 전달한다. 기존 소유 slice의 가중치는 조회하며, 변경은 별도 요청 API로 수행한다.

### Unit 관찰과 제어 요청

- 동작 — slice와 scope의 상태·소속·위임·소유 표식을 관찰한다. 제어 전 소유자 설명, transient 상태, 부모 계층, InvocationID, 실제 cgroup 디렉터리의 device·inode를 다시 확인한다. 부모 slice가 다른 소유자이거나 위임된 경우도 제어를 거절한다.
- 사용 기술 — GetUnit, 공통 Unit 및 타입별 Slice·Scope D-Bus 속성을 조회한다. StopUnit과 SetUnitProperties의 성공은 요청 수락으로 반환한다. 완료 여부와 적용 가중치는 이후 관찰로 확인한다.
- 핵심 코드 — [cgroup_manager.c](../src/cgroup_manager.c)의 arg_cgroup_observe(), revalidate(), arg_cgroup_stop(), arg_cgroup_set_weight().
- slice 종료 전 커널 점유가 비어 있는지 확인하고, ListUnits에 자식 Unit이 남아 있으면 재시도 오류를 반환한다.

### 커널 파일 조회와 오류 구분

- 동작 — cgroup.events의 populated, cgroup.procs의 PID 목록, cpu.weight의 가중치를 읽는다. 실패하면 출력 인자를 변경하지 않는다. 파일 누락·권한 오류·재시도·잘못된 숫자를 구분한다.
- 사용 기술 — 디렉터리별 openat과 O_NOFOLLOW로 경계를 확인한다. EINTR을 재시도하고 부분 읽기를 이어서 처리하며, uint64 범위와 커널 값 범위를 검사한다. 샘플 전후의 Unit 동일성을 재확인한다.
- 핵심 코드 — [cgroup_manager.c](../src/cgroup_manager.c)의 open_file(), read_line(), parse_number(), arg_cgroup_read_populated(), arg_cgroup_read_pids(), arg_cgroup_read_weight(), arg_cgroup_sample().

## 주요 변경 사항

- [include/cgroup_manager.h](../include/cgroup_manager.h)에 입력·반환값, 출력 유효성, 메모리 소유권, Controller 스레드 경계와 요청 수락 계약을 정의했다.
- [src/cgroup_manager.c](../src/cgroup_manager.c)에 실제 Linux·sd-bus 구현을 추가했다.
- [tests/test_cgroup_manager.c](../tests/test_cgroup_manager.c)에 파일 fixture, 격리된 D-Bus peer와 명시적으로 실행하는 사용자 세션 통합 검증을 추가했다.
- [tests/Makefile](../tests/Makefile)에 해당 단위 테스트의 libsystemd 플래그를 등록했다. Issue #9의 테스트 등록 규칙을 사용한다.

## 검증 결과

Ubuntu 24.04 컨테이너의 일반 사용자로 GCC 13.3.0, GNU Make와 libsystemd를 사용해 저장소 루트에서 실행했다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean
make CFLAGS="-std=c11 -Wall -Wextra -Werror"
make -f tests/Makefile test CFLAGS="-std=c11 -Wall -Wextra -Werror"
```

- 제품 빌드, C 테스트 실행 파일 2개와 Python 3 PTY 테스트 4개가 통과했다.
- 다른 소유자·위임된 부모·재생성된 InvocationID·다른 inode에 대한 제어 거절, 비활성·제거 Unit, 권한 오류, 파일 누락, EINTR·부분 읽기·EAGAIN, 숫자 오류, 경로 이탈·심볼릭 링크를 확인했다.
- 실제 적용을 지연시키는 D-Bus 모의 응답으로 요청 수락 후에도 커널 가중치가 별도 관찰값으로 유지되는 것을 확인했다.
- AddressSanitizer·UndefinedBehaviorSanitizer 실행과 GCC -fanalyzer 정적 분석이 통과했다.

실제 systemd·커널 검증은 Ubuntu 24.04.4 LTS VM의 일반 사용자 세션에서 수행했다. VM에 빌드 의존성이 준비되어 있지 않아 같은 Ubuntu 24.04 컨테이너에서 빌드한 검증 실행 파일을 사용자 승인 후 전달하고 SHA-256을 대조했다. 원격 터미널에서 mktemp로 만든 arg_verify_dir 안의 실행 파일에 아래 모드를 지정해 종료 코드 0을 확인했다.

```bash
"$arg_verify_dir/verify" --integration
```

- systemctl --user show의 ControlGroup과 조회 결과를 대조해 동일 부모의 Agent·App slice 경로를 확인했다. 커널 가중치는 각각 350과 650이었다.
- 테스트 scope에서 populated=1, PID 1개를 관찰했고 `/proc/<pid>/cgroup`의 소속이 ControlGroup과 일치했다.
- 가중치 변경 요청 후 커널의 777을 관찰했다. StopUnit 수락 후 테스트가 소유한 직접 자식을 회수했다.
- 테스트가 만든 scope와 세 slice를 종료했다. 임시 전송 서버는 파일 수신 뒤 종료했다.
- 최초 실측에서 초기 CPUWeight를 지정하지 않은 scope의 cpu.weight가 없음을 오류로 보고했다. 통합 테스트의 scope 생성 인자에 CPUWeight=100을 추가해 정상 경로를 검증했다.
- 최신 Issue 본문을 다시 읽어 작업 목록과 완료 조건을 전체 변경 및 검증 결과에 대조했다.

## 추가 장애 검증

- [tests/test_cgroup_manager.c](../tests/test_cgroup_manager.c)의 test_bus_failures()에서 격리된 sd-bus 서버의 응답을 생략하고, 클라이언트의 실제 80ms 제한시간 만료를 확인했다. GetUnit, Properties.Get, StartTransientUnit, StopUnit, SetUnitProperties가 ETIMEDOUT과 ARG_CGROUP_RETRY를 반환했다. 조회 실패 시 출력과 제어 요청 횟수가 보존됐다.
- 생성 요청을 서버가 처리한 뒤 응답을 받지 못한 상황에서 다시 조회·재시도했다. 기존 Unit을 확인해 중복 StartTransientUnit 요청이 발생하지 않았다. 종료·가중치 변경의 응답 누락도 종료 상태나 적용 가중치로 확정되지 않았다.
- 테스트용 연결을 끊어 ARG_CGROUP_RETRY와 기존 출력 보존을 확인했다. 이 검증은 전용 D-Bus peer에서 수행했다.
- 실제 Ubuntu 24.04.4 일반 사용자 세션의 test_removed_cgroup()에서 테스트 scope의 세 커널 파일을 읽기 전에 열어두고 scope를 종료했다. cgroup 경로의 제거를 확인한 뒤 기존 파일 디스크립터로 읽었을 때 cgroup.events, cgroup.procs, cpu.weight 모두 커널의 ENODEV를 반환했다. 모듈은 이를 ARG_CGROUP_MISSING으로 구분했다.
- 제거된 경로를 다시 조회했을 때 populated, PID 목록과 가중치를 정상값으로 반환하지 않았고 이전 출력값을 보존했다. 상위 샘플 API도 실패를 반환했다.
- 실제 외부 Unit인 init.scope에 대한 종료·가중치 변경은 ARG_CGROUP_NOT_OWNED로 거절됐다.
- 이 추가 검증을 포함한 VM 통합 테스트에서 integration-exit=0과 테스트 scope·slice 종료 결과를 확인했다. 재연결 후 테스트용 임시 실행 파일이 없고 관련 scope·slice 조회 결과가 0개임을 확인했다. 컨테이너의 전체 단위·PTY 테스트와 메모리 검사도 다시 통과했다.
