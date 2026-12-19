# 발표용 MVP 인수 테스트

## 적용 범위

[Issue #23](https://github.com/sys-arg/arg-ubuntu/issues/23)의 기능 정확성과 측정 가능 여부를 Ubuntu 24.04 일반 사용자 세션에서 확인한다. WSL2에서는 WSLg에서 실제 창을 확인한다. CPU Share 비교 실험, App 응답성, Agent 작업량, 유휴 CPU 활용 및 오버헤드 측정은 [#24](https://github.com/sys-arg/arg-ubuntu/issues/24)에서 수행한다. 같은 Linux 계정에서 인수 테스트와 성능 측정을 순차 실행한다. [#45 검증 범위](https://github.com/sys-arg/arg-ubuntu/issues/45) · [#46 MVP 범위](https://github.com/sys-arg/arg-ubuntu/issues/46)

## 2026-12-03 단계별 검증 계획

| 검증 시점 | 실행할 범위 |
| --- | --- |
| 사전 준비 | 환경 점검, 빈 Unit 인벤토리와 명시적으로 선택한 PID의 수집, 조회 오류 처리. 기존 C·PTY 및 PR 실측은 해당 검증 기록에서 참조한다. |
| [PR #48](https://github.com/sys-arg/arg-ubuntu/pull/48)이 `dev`에 병합된 뒤 | BUILD, UI, 세 프리셋·Custom의 커널 적용, 빈 Monitor, Controller의 잠금·미연결 요청 거절·빈 Stop All·정상 및 오류 정리. 실행 중 정책 확인은 실제 Run 이후에 반복한다. |
| 실제 Registry·Run·생명주기 통합 뒤 | REGISTRY, RUN, CGROUP, 실행 중 WEIGHT·MONITOR, LIFE, CONTROLLER의 실제 요청 완료, DEMO. 발표 App이 scope를 이탈하면 재편입까지 확인한다. |

2026-12-03 준비 기준은 `bbe4348cddeb0be5ff21c009fdbb8afee6e8fd96`이다. [#19](https://github.com/sys-arg/arg-ubuntu/issues/19)는 완료됐고 [PR #47](https://github.com/sys-arg/arg-ubuntu/pull/47)과 [PR #48](https://github.com/sys-arg/arg-ubuntu/pull/48)은 확인 시점에 열려 있다. PR #48의 정책·빈 Monitor·Controller 실측은 해당 PR에서 검증한 커밋의 기록이다. 화면 fixture는 [PR #43](PR43.md), cgroup·정책·Monitor 검증은 [PR #35](PR35.md), [CPU 가중치 정책](cpu-policy.md), [PR #36](PR36.md)에서 확인한다.

실행 및 실패 사례 준비에는 해당 커밋에 병합된 [#12 Registry](https://github.com/sys-arg/arg-ubuntu/issues/12), [#17 Run](https://github.com/sys-arg/arg-ubuntu/issues/17), [#20 scope 재편입](https://github.com/sys-arg/arg-ubuntu/issues/20), [#21 LIFE](https://github.com/sys-arg/arg-ubuntu/issues/21)의 공개 인터페이스를 사용한다. 발표 프로그램 조합, 최신 Registry 결과의 시험 방법, 확정 PID·scope·회수의 제품 관측 경로는 [#22](https://github.com/sys-arg/arg-ubuntu/issues/22) 연동에서 확인한다. 필요한 경로가 미확정이면 해당 단계를 `BLOCKED`로 남긴다. 자동 설치, 전체 프로그램 조합 및 Keep Programs 이후 복구는 [#46](https://github.com/sys-arg/arg-ubuntu/issues/46)의 후속 범위다.

## 준비 및 증거 수집

저장소 루트의 검증 전용 Bash에서 실행한다. 같은 Linux 계정에 다른 ARG 세션, 통합 테스트 또는 #24 성능 측정이 없는지 작업자와 확인한 뒤 진행한다. 실행할 제품의 커밋과 작업 트리를 기록하고 해당 체크아웃에서 직접 빌드한다. 보조 터미널에서 제품을 다시 실행하는 CONTROLLER 검증을 할 때도 같은 디렉터리와 XDG 값을 명시한다.

```bash
umask 077
work=$(mktemp -d /tmp/arg-acceptance.XXXXXXXX) || exit 1
work_inode=$(stat -Lc '%d:%i' -- "$work") || exit 1
mkdir -- "$work/state" "$work/data" "$work/config" "$work/profiles" || exit 1
export XDG_STATE_HOME="$work/state"
export XDG_DATA_HOME="$work/data"
export XDG_CONFIG_HOME="$work/config"
git rev-parse HEAD
git status --short --branch
tests/integration/check_environment.sh >"$work/environment.txt"
printf 'environment_status=%s\n' "$?"
cat "$work/environment.txt"
tests/integration/collect_evidence.sh >"$work/baseline.txt"
printf 'baseline_status=%s\n' "$?"
cat "$work/baseline.txt"
```

- 환경 점검 `0`은 도구가 확인한 전제 조건을 충족했다는 뜻이다. `1`이면 항목별 영향과 함께 실행 가능한 단계만 진행한다. `systemctl --user` 조회와 `sd_bus_open_user()` 진단 결과를 각각 기록한다. 진단은 기존 GCC·`pkg-config`·`libsystemd`로 임시 바이너리를 빌드하고 제한 시간 안에 실행한 뒤 지운다. 진단 준비·빌드·실행·정리 실패는 `1`이다. [진단 재현 명령](PR49.md)
- Agent는 `systemd-run`, PATH에서 확인한 실행 가능한 일반 파일 xterm과 `DISPLAY`가 가리키는 X11/XWayland 연결이 필요하다. 환경 점검은 Registry와 같은 `/usr/bin/xdpyinfo`로 연결을 조회한다. App은 X11/XWayland 연결 또는 Wayland 소켓 후보를 기록한다. PATH의 후보·해석 경로와 출처 표시는 탐색 참고값이다. 실제 창 표시·Running은 RUN에서, Ready는 제품 Registry에서 판정한다.
- `XDG_STATE_HOME`은 ARG 상태를, `XDG_DATA_HOME`은 관리 앱 루트(`$XDG_DATA_HOME/arg/apps`)를 시험 디렉터리에 둔다. `XDG_CONFIG_HOME`의 격리 효과는 프로그램의 지원 여부를 확인한다. 같은 UID에서는 User Manager, `XDG_RUNTIME_DIR`와 `/run/user/<UID>/arg/controller.lock`이 공유된다. 기존 Controller 잠금, ARG Unit 또는 `arg` 프로세스가 보이면 제품 실행을 보류하고 사용 상황을 확인한다.
- RUN 전 발표 프로그램별로 병합된 실행 모듈과 프로그램 자체가 지원하는 프로필·설정 경로를 확인해 `$work/profiles` 아래 새 프로필 또는 별도 시험 계정으로 실행한다. 실제 프로필과 로그인·사용자 데이터를 공유하지 않는지 확인하고, 격리 계약이나 실행 백엔드가 없으면 해당 사례를 `BLOCKED`로 기록한다. 개발 중인 AI 세션과 기존 앱은 시험 대상에서 제외한다. [#17 독립 실행](https://github.com/sys-arg/arg-ubuntu/issues/17)
- 수집기 기본 실행은 ARG 이름의 Unit 인벤토리와 관측된 기본 slice를 읽는다. 인벤토리가 비어 있으면 `none listed; no managed integration evidence`를 기록한다. 개별 scope의 이름은 Controller의 확정 경로에서 얻어 `--unit`으로 지정한다. `--pid`와 `--external-pid`는 관측 대상에 붙이는 표지이며 소유권은 제품에서 확인한다.
- 수집기 반환값 `0`은 요청된 조회와 출력의 성공을 뜻한다. `1`은 조회·출력 실패 또는 누락된 관측값을, `2`는 인자 오류나 일반 사용자 조건 위반을 뜻한다. 빈 `cgroup.procs`는 `<empty>`로 출력된다. 확인된 Unit 부재와 조회 실패는 별도 진단으로 기록한다. 실제 종료는 다른 생명주기 관측값과 함께 판정한다. Unit과 PID는 순차 읽기이므로 상태가 움직이는 구간에서는 재수집한다.

RUN 이후 보조 터미널에서 다음 명령을 실행한다. 변수에는 해당 실행에서 확인한 Unit 이름과 실제 메인 PID를 입력한다. 외부 비교 프로세스가 있으면 `--external-pid "$external_pid"`를 추가한다. `>...`는 검증자가 임시 기록을 보관하기 위한 셸 리다이렉션이다.

```bash
tests/integration/collect_evidence.sh \
  --unit arg-agent.slice --unit arg-app.slice \
  --unit "$agent_scope" --unit "$app_scope" \
  --pid "$agent_pid" --pid "$app_pid" >"$work/running.txt"
printf 'collector_status=%s\n' "$?"
```

## 시험 종료와 정리

시험 전 기록한 인벤토리와 시험 인스턴스 ID·PID/start time·Unit을 대조한다. ARG가 만든 시험 인스턴스만 제품의 Stop 또는 Stop All로 종료한다. 실제 메인 종료와 필요한 직접 자식 회수, scope 점유 해제 및 Unit 상태를 LIFE 절차로 확인한다. 락 검사와 Unit 목록을 다시 수집해 기존 Unit과 프로세스가 유지됐는지 비교한다. 이름만으로 PID 또는 Unit을 종료하거나 기존 Unit과 프로필을 정리하지 않는다. 조회나 소유권이 불확실하면 정리를 보류하고 증거 경로와 이유를 남긴다.

시험 인스턴스가 회수되고 필요한 증거를 외부 공유용으로 별도 보관한 뒤, 최초 기록한 디렉터리의 소유자와 inode가 일치할 때만 해당 임시 디렉터리를 삭제한다. 다른 터미널에서 실행 중인 검증은 먼저 종료하고 검증 전용 Bash에서 아래 명령을 실행한다.

```bash
if [[ ${work:-} =~ ^/tmp/arg-acceptance\.[a-zA-Z0-9]{8}$ && -O $work && -d $work && ! -L $work ]] &&
   actual_inode=$(stat -Lc '%d:%i' -- "$work") && [[ $actual_inode == "$work_inode" ]]; then
  rm -r --one-file-system -- "$work"
fi
```

## BUILD

일반 사용자 환경에서 제품 빌드, 전체 회귀 및 실제 진입점을 확인한다. Controller가 연결된 깨끗한 체크아웃에서 실행한다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c &&
  make clean && make && make -f tests/Makefile test &&
  ./arg
```

의존성 확인의 종료 코드와 C·Python PTY 결과를 기록한다. `./arg`가 일반 사용자 터미널에서 초기 TUI를 표시하고 정상 종료하는 것까지 확인하면 성공이다. `BUILD` 행에 커밋, 의존성·빌드·테스트 결과, 초기 화면 및 종료 코드를 남긴다.

## UI

BUILD에서 진입한 실제 TUI로 Run, Weight, Monitor, Stop, Help, Exit를 탐색한다. 방향키, Enter, Esc/Back을 누르고 Main에서 Page Up/Down으로 Activity Log를 이동한다. Custom 값을 방향키로 편집하는 중 창을 줄였다 키워 선택과 편집 상태 유지 여부를 확인하고 Esc로 취소한다.

실제 정책을 제출한 직후 창 크기 변경과 메뉴 이동을 반복한다. 보조 터미널의 `collect_evidence.sh` 출력과 Activity Log 이벤트 시점을 대조하고, Pending 구간에 입력과 화면 갱신을 확인했는지 기록한다. 메뉴 경로·선택·스크롤과 로그 탐색이 유지되고 정책 완료 전 입력이 처리되면 성공이다. Pending 구간을 관측하지 못했다면 중첩 확인을 `NOT TESTED`로 남긴다. `UI` 행에 화면 크기, 키 순서, 로그 및 시점 증거를 남긴다.

## REGISTRY

Registry 연동이 병합된 제품에서 발표 환경에 정상 설치된 Agent와 App을 각 1종 선택한다. `Run → Agent/App → 프로그램`을 열고 초기 탐색 및 Run 직전의 최신 결과와 실패 이유를 합의된 제품 관측 경로로 확인한다. 필요하면 환경 점검의 PATH 결과를 함께 남긴다.

두 프로그램 모두 최신 결과의 `Presence=Present`, `Executable=Passed`, `Runtime=Passed`와 유효한 Linux 절대 실행 경로를 확인하면 Ready 사례가 성공이다. 제품을 시작하기 전 미설치 프로그램이나 기본 실행 조건을 충족하지 않는 프로그램이 있는 격리 환경을 준비한다. Run 메뉴에서 실패 이유와 실행 가능 여부를 확인하고 설치 확인은 취소한다. 새 확인이 진행 중이거나 실패한 상태에서 이전 Ready로 Run이 진행되지 않아야 한다. Ready 시점과 실제 Running 시점은 각각 기록한다. `REGISTRY` 행에 발표 프로그램 이름, 현재 세 가지 판정, 최신 여부, 실패 이유와 UI 증거를 남긴다.

## RUN

Registry Ready, 실행 모듈 연동, 실제 GUI 세션이 확보된 상태에서 `Run → Agent → 프로그램`, `Run → App → 프로그램`을 각각 실행한다. Activity Log와 인스턴스 상태에서 요청 수락, Starting, 실제 Running 및 실패의 시점을 확인한다. Agent의 독립 xterm에서 입력이 ARG TUI로 전달되지 않는지 확인하고, App 창을 직접 열어 격리 프로필 또는 합의된 독립 실행 환경을 확인한다. 한 번은 기본 실행 조건 실패가 확인된 격리 사례에서 사유가 전달되는지도 확인한다.

`collect_evidence.sh --unit … --pid …`의 scope와 실제 메인 PID를 각각 CGROUP 절차로 대조한다. 두 창 표시, 독립 실행 환경, 실제 소속·Running 및 실행 실패 전달이 확인되면 성공이다. `RUN` 행에 창과 입출력 관찰, 인스턴스 ID·요청 상태 및 오류 근거를 남긴다.

## CGROUP

두 프로그램이 Running일 때 준비 절차의 수집 명령을 실행한다. Unit의 `LoadState`·`ActiveState`·`SubState`·`ControlGroup`, 두 slice의 경로, scope의 `Slice`, `cgroup.events`와 `cgroup.procs`를 읽는다. 각 PID의 `StartTimeTicksSinceBoot`를 제품이 확인한 동일 인스턴스 정보와 대조하고, `/proc/PID/cgroup`의 `0::` 경로가 해당 scope의 `ControlGroup`과 일치하거나 제품이 확인한 하위 cgroup인지 확인한다. 하위 cgroup을 사용하는 경우 직접 목록인 `cgroup.procs`와 하위 소속을 각각 기록한다.

실행 직후와 App이 안정화된 뒤에 다시 수집한다. 발표 App이 이탈하는 경우 제품의 Starting/Unknown, [#20](https://github.com/sys-arg/arg-ubuntu/issues/20)에서 확인한 동일 인스턴스의 재편입 결과 및 재조회한 소속을 기록한다. 재편입이 필요하고 연동이 없으면 `BLOCKED`다. 가능하면 같은 프로그램의 별도 시험 인스턴스를 외부에서 실행해 `--external-pid`로 수집하고, 관리 scope 및 TUI 관리 목록과 비교한다. 관리 대상 두 인스턴스의 실제 소속과 외부 비교 대상의 독립 소속을 확인하면 성공이다. `CGROUP` 행에 PID/start time, Unit·경로, 이탈 및 재확인 근거를 남긴다.

## WEIGHT

Controller와 정책 연동이 확인되면 `Weight`에서 아래 정책을 차례로 제출한다. 최초 값과 요청 직후·완료 후를 `collect_evidence.sh --unit arg-agent.slice --unit arg-app.slice`로 읽는다. 두 프로그램이 Running일 때 동일 절차를 반복한다.

| 정책 | Agent `cpu.weight` | App `cpu.weight` |
| --- | ---: | ---: |
| Balanced | 100 | 100 |
| Weight to App | 100 | 400 |
| Weight to Agent | 400 | 100 |
| Custom (`p`는 Agent 1~99%) | `5 × p` | `5 × (100 − p)` |

Custom에서 예를 들어 51%를 선택하고 Enter로 제출해 255/245를 확인한다. 방향키 편집 또는 취소로 기존 커널 값이 바뀌지 않는지도 확인한다. 수락·Pending을 기록하고 작업 완료 뒤 `Applied`와 양쪽 게시값이 각각 커널 값 및 정책 표와 일치하면 성공이다. 읽기가 불확실하면 Pending 또는 Unknown과 게시 사유를 남긴다. `WEIGHT` 행에 정책별 요청·완료 시각, Controller 게시값과 실제 `cpu.weight`, 실행 중 여부를 남긴다. [정책 변환과 저장](cpu-policy.md) · [Controller–TUI 계약](../include/controller_view.h)

## MONITOR

Controller가 연결되면 `Monitor → All Groups`, `Agent Group`, `App Group`에서 빈 그룹을 관측한다. 실제 실행 연동 뒤 각 그룹의 확정 관리 scope를 대상으로 준비 절차의 수집 명령을 두 번 이상 실행한다. 각 샘플에서 `cpu.stat`의 `usage_usec`, `memory.current`, Unit·점유 상태, `UptimeSeconds` 및 같은 시점의 TUI 표시를 기록한다. 평소와 같은 가벼운 프로그램 사용으로 카운터가 움직이는 구간과 유휴 구간을 각각 관측한다.

- 같은 scope의 두 관측값 차이를 그룹별로 합산한다. CPU 사용률은 `그룹 Δusage_usec ÷ 경과 마이크로초 × 100`이며 코어 한 개가 100%에 해당한다. CPU Share는 같은 구간의 `그룹 Δusage_usec ÷ (Agent Δ + App Δ) × 100`이다.
- 메모리는 확인된 관리 scope의 `memory.current` 합계를 `1024²`로 나눠 MiB로 대조한다. 그룹 slice 수치는 참고값으로 남긴다. scope 교체·중첩, 관측 시점 차이, Monitor 샘플 구간, 반올림 및 백그라운드 활동을 기록한다. 비교는 관측값과 방법에 근거하며 고정 허용 오차는 정하지 않는다.
- CPU 첫 유효 카운터의 `Warm-up`, 양쪽 Δ가 0일 때 Share의 `Idle / N/A`, 읽기나 소속을 확인할 수 없을 때 `Unavailable`을 각각 기록한다. 첫 샘플 이전도 `Unavailable`일 수 있다. 조회 실패 사례는 합의된 격리 검증 경로에서만 재현한다. `running`은 메인 PID가 확인된 실행 수이고 `monitored`는 측정 가능한 관리 scope 수다.

실행 목록의 실제 scope 통계와 TUI 집계를 대조해 차이를 설명할 수 있고 초기·유휴·조회 불가 상태가 계약대로 표시되면 성공이다. `MONITOR` 행에 원시 카운터, 시각·구간, 계산값, TUI 표시 및 차이 원인을 남긴다. [Monitor 공개 계약](../include/monitor.h)

## LIFE

생명주기 연동과 CGROUP의 대상 식별을 마친 뒤, 외부 비교 프로세스와 검증용 프로필의 무해한 파일을 준비한다. `collect_evidence.sh`로 전후 PID/start time, Unit 상태, scope 점유를 읽는다. 실제 프로그램의 종료 동작과 ARG 화면 상태도 기록한다.

1. 동작 중인 Agent 또는 App 하나를 자체 종료한다. 해당 실행의 종료가 반영되고 Monitor 및 활성 목록에서 빠지는지 확인한다.
2. 두 인스턴스를 실행한 상태에서 `Stop`에 들어가 하나를 선택한다. 확인 화면의 기본 `Cancel`을 확인한 뒤 선택한 인스턴스만 종료한다. 다른 관리 인스턴스의 동일 PID/start time과 소속이 유지되는지 확인한다.
3. 다시 두 인스턴스를 실행하고 `Exit → Stop All and Exit`를 선택한다. 수락 직후와 실제 종료 후를 수집하고 TUI가 완료 전에 닫히는지 관찰한다.

종료 대상마다 실제 메인 종료, `cgroup.events`의 점유 해제와 Unit 비활성·제거, 해당 직접 자식의 회수를 확인한다. Controller가 종료되기 전 `ps -o pid,ppid,state --ppid "$controller_pid"`로 알려진 직접 자식을 대조한다. Controller 종료와 동시에 끝나는 경우 합의된 reaper 이벤트나 검증 기록으로 회수를 확인한다. PID 조회 오류만 있으면 종료 확인을 보류한다. 외부 비교 PID/start time과 자체 소속, 검증용 파일의 `sha256sum`이 전후 유지되면 보호 조건이 충족된다. `LIFE` 행에 세 종료 방식별 요청·완료, 회수 근거와 외부 대상·파일의 전후 증거를 남긴다.

## CONTROLLER

실제 제품을 격리 환경에서 시작한다. 일반 사용자 보조 터미널에서 같은 UID로 `./arg`를 다시 실행해 잠금 오류와 첫 세션 유지 여부를 관찰한다. 정책 적용 중 메뉴 이동과 Resize를 수행하고 Monitor 샘플 갱신 및 Activity Log를 확인한다. 미연결 Run 등이 있으면 사용 불가 이유와 게시 상태를 확인한다. 실행과 생명주기 연동 뒤에는 요청 수락, 정책 또는 실행 완료, 실제 실패가 각 요청의 상태에 맞게 전달되는지 RUN·WEIGHT·LIFE의 시점과 대조한다.

정상 종료 전후에 `stty -g`를 같은 터미널에서 비교하고 상태 수집기로 Unit·점유를 확인한다. 정상 종료의 잠금 해제는 환경 점검 및 다음 정상 실행으로 확인한다. 오류 경로는 첫 세션 종료 뒤 파일이 없는 격리 디렉터리의 버스 주소를 자식 프로세스에만 지정해 확인한다.

```bash
stty -g
DBUS_SESSION_BUS_ADDRESS="unix:path=$work/absent-bus" ./arg
printf 'arg_exit=%s\n' "$?"
stty -g
tests/integration/check_environment.sh
```

입력·Resize·측정이 유지되고 중복 실행 차단, 실제 오류 사유, 종료 코드, 터미널 복원 및 잠금 해제가 확인되면 성공이다. 기존 Unit과 제품이 이번 세션에 만든 Unit의 상태를 비교하고, 남아 있는 빈 slice의 계약과 실제 점유를 기록한다. `CONTROLLER` 행에 요청 상태·로그, 두 번째 실행 및 오류 실행의 종료 코드, 정리 증거를 남긴다. [Controller–TUI 계약](../include/controller_view.h)

## DEMO

앞 단계에서 검증한 동일 커밋, 동일 발표 프로그램 및 실제 GUI 세션을 사용한다. `./arg` 실행 → Agent·App Run → `collect_evidence.sh`로 관리 그룹과 PID 확인 → Weight 변경 및 양쪽 커널 가중치 확인 → Monitor의 실제 카운터 갱신 확인 → 선택 Stop 또는 자연 종료 → `Exit → Stop All and Exit`를 순서대로 수행한다. 종료 후 `collect_evidence.sh`로 Unit·점유를 확인하고 외부 대상이 유지되는지 대조한다.

하나의 세션에서 전 과정이 재현되고 동일 커밋과 환경을 [#24](https://github.com/sys-arg/arg-ubuntu/issues/24) 실측에 사용할 수 있으면 성공이다. `DEMO` 행에 실행 순서, 시작·종료 시각, 확인한 커밋, 창·scope·가중치·Monitor 및 종료 증거를 남긴다.

## 결과 판정 기준

`PASS`는 실제 검증을 수행해 성공 기준을 충족한 경우, `FAIL`은 실제 수행에서 기준을 충족하지 못한 경우다. `BLOCKED`는 백엔드·환경이 준비되지 않은 경우, `NOT TESTED`는 아직 실제 수행하지 않은 경우, `DEFERRED`는 합의에 따라 MVP 이후로 연기한 경우다. 부분 진행은 행을 나눠 기록하고 각 실제 관측값의 실행 위치를 남긴다.

## 사전 준비 기록

| 항목 | 준비 시점의 제품 검증 상태 | 근거 또는 다음 확인 조건 |
| --- | --- | --- |
| BUILD · 클린 빌드와 회귀 | NOT TESTED | 사전 준비에서 미실행 |
| BUILD · `./arg` 초기 화면 | BLOCKED | 이 커밋의 `./arg` 대화형 진입점 미연결 |
| UI | BLOCKED | 실제 제품 TUI 진입 및 Controller 정책 연동 필요 |
| REGISTRY | BLOCKED | Registry 연동 필요 |
| RUN | BLOCKED | Registry·실행 백엔드 연동 및 실제 GUI 확인 필요 |
| CGROUP | BLOCKED | Agent/App 실제 관리 scope 필요 |
| WEIGHT | BLOCKED | Controller 정책 연동, 실행 중 확인에는 Run도 필요 |
| MONITOR | BLOCKED | Controller 연동 뒤 빈 상태, Run 연동 뒤 점유 scope 실측 |
| LIFE | BLOCKED | 실제 Run·생명주기 연동 필요 |
| CONTROLLER | BLOCKED | PR #48 병합 뒤 기본 경로, 후속 연동 뒤 실제 실행·종료 완료 |
| DEMO | BLOCKED | 실제 MVP 백엔드 통합 필요 |

2026-12-03 사전 준비에서 WSL2 Ubuntu 24.04.4 일반 사용자 세션, Linux `6.18.58.1-microsoft-standard-WSL2`, x86_64, systemd 255, CPU affinity `0-15` 및 cgroup v2를 확인했다. 환경 점검은 `0`을 반환했다. 수집기는 ARG Unit이 없는 상태에서 명시적으로 지정한 시험용 `sleep` PID의 `/non-systemd` 소속과 start time을 읽고 `0`을 반환했다. 없는 Unit과 PID는 `UNAVAILABLE`로 표시하고 `1`을 반환했다. 이 기록의 SHA는 위 준비 기준과 같으며 실제 제품 인수 결과는 표의 상태를 따른다.

PR #49 리뷰 대응에서 최신 `dev`(`3340716fe1082f698357d6051c6af4fadcfc51aa`)를 커밋 없이 병합한 검증 대상의 클린 빌드, `./arg --help`, C 11개·PTY 24개를 다시 확인했다. WSL2의 두 D-Bus 조회 경로, 실제 X11 연결 및 시험 PID 조회도 확인했다. 제품 초기 화면과 통합 인수 항목은 위 표의 차단 조건을 따른다. 검증 대상과 실패 재현은 변경 기록에 있다. [PR #49 변경 기록](PR49.md)

## 결과 기록 양식

각 실행의 결과는 다음 양식에 추가한다. 인증 정보와 개인 식별 정보를 가린 증거를 참조하고 제품 커밋은 빌드에 사용한 SHA를 적는다.

```text
환경(일시·Ubuntu/커널·WSLg·CPU affinity·동시 실행 여부) | 제품 SHA | 테스트 ID와 사례 | 상태 | 실행 명령/키 순서·반환값 | 관측값과 증거(파일·시각) | 실패/차단/연기 이유
```

## 최종 MVP 검증 환경과 기준 커밋

2026-12-07 KST에 Ubuntu 24.04.4 LTS, WSL2/WSLg, Linux `6.18.58.1-microsoft-standard-WSL2`, x86_64, 일반 사용자 UID 1000 환경에서 검증했다. GCC 13.3.0, GNU Make 4.3, Python 3.12.3, systemd 255.4, cgroup v2를 사용했다. CPU affinity는 `0-15`였고 논리 CPU는 16개였다. Linux 쪽 xterm, Codex CLI 0.173.0과 Google Chrome을 사용했으며 사용자 D-Bus와 X11/XWayland 연결을 확인했다.

환경 점검은 기존 transient Unit에 대한 수동 검토가 필요해 `1`을 반환했다. `arg.slice`, `arg-agent.slice`, `arg-app.slice`의 소유권과 빈 점유 상태를 확인하고 재사용했다. Controller lock 보유자와 같은 UID의 ARG 프로세스가 없음을 확인한 뒤 별도 XDG 시험 디렉터리에서 실행했다. 후속 Codex 실행에서는 `CODEX_HOME`도 분리했다. 초기 Codex 로그인 정보 격리와 전용 프로필의 전체 정리는 실제 증거가 부족하다. 환경과 종료 상태는 #23 작업에 사용자가 제공한 터미널 출력과 관측 기록에 근거한다.

| 단계 | 커밋 | 실제 제품 증거와 자동 검증 보고 |
| --- | --- | --- |
| 초기 실제 통합 인수 | `aab460e601be3359e6ed03234bce669ea80db6f6` | 2026-12-07 00시대~01시대 KST에 Codex·Chrome 실행, scope, 정책, Monitor 및 생명주기 관측. 작성자 자동 검증 C 17/17, Python PTY 25/25. |
| 데모 UI 이식 | `32636e5b589d7fc3faae99d79356ead52cde9e55` | 작성자 자동 검증 C 17/17, Python PTY 26/26. |
| 최종 리뷰 결함 수정 및 제품 스모크 | `3977d220353d57fbea049178e87beb9efaddef0e` | 2026-12-07 01:53:38 KST 종료 후 실측 수집. 작성자 자동 검증 C 17/17, Python PTY 27/27. |
| Chrome 시작 페이지와 Custom 개선 | `7a48daf4a13faddaf0768221a540aa69ce7c64a6` | 2026-12-07 02:09:54 KST 종료 후 실측 수집. 작성자 전체 재실행 C 17/17, Python PTY 28/28. |
| `dev` 병합 | `1667fcc060f4b2cc597f73b61de9fe5fa3bce910` | PR #54가 2026-12-07 05:15:37 KST에 병합됐다. 최종 후보와의 Git diff가 비어 있고 트리 SHA가 일치한다. 검증 실행 시점의 SHA는 위 후보별 기록을 따른다. |

실제 제품 증거는 사용자 제공 터미널 출력·관측 기록과 PR #54의 단계별 실측 요약을 사용했다. Codex 작성자 자동 검증의 명령과 결과는 #22 변경 기록에 있다. 해당 기록의 `남은 실제 인수` 절은 자동 검증 단계의 기록이다. BUILD의 자동 검증에는 의존성 점검, 기본 클린 빌드, C11 `-Wall -Wextra -Werror` 빌드와 `./arg --help`가 포함된다. C 숫자는 테스트 실행 파일 수다. Controller–ncurses PTY와 Process/Lifecycle 결합 회귀는 대체 백엔드를 사용한다. [PR #54](https://github.com/sys-arg/arg-ubuntu/pull/54) · [#22 통합 변경 기록](PR-pending-22.md)

사전 준비 도구 결과와 모듈별 검증의 적용 범위는 각 변경 기록에 따른다. 특히 #20 검증 도구와 #21 독립 리뷰에서 관측한 Chrome 이탈·재편입은 해당 버전의 모듈 검증 증거다. 최종 통합 제품에서 이탈 후 재편입한 사례는 아래 CGROUP 행에 기록한 증거 범위를 따른다. [PR #49 준비](PR49.md) · [PR #50 실행](PR50.md) · [PR #52 scope 재편입](PR52.md) · [PR #53 생명주기](PR53.md)

## 최종 MVP 실제 인수 판정

아래 `PASS`의 범위는 개별 행에 적은 실제 제품 사례다. 자동 회귀는 실제 증거가 더 필요한 행에 참고로 표시했다. 커밋별 재현 절차는 위 BUILD~DEMO를 따른다.

| 항목 | 판정 | 관측 결과 또는 남은 증거 |
| --- | --- | --- |
| BUILD · 실제 진입점 | PASS | 일반 사용자 `./arg`에서 초기 TUI 표시와 정상 종료 코드 `0`을 관측했다. 의존성·기본/엄격 빌드와 전체 회귀는 위 작성자 보고에 기록했다. |
| UI · 기본 화면·입력 | PASS | Main과 Activity Log, Full/Compact 전환, Resize, 메뉴 이동, 실제 Run·Weight·Monitor·Stop·Exit 및 요청·종료 상태 표시를 확인했다. 이식한 데모 UI와 최종 Custom의 좌우 비율 조정, 상하 Apply/Cancel 선택, 게이지 반영을 스모크에서 확인했다. |
| UI · 실제 Pending 중 입력 | NOT TESTED | 대기 중 입력·Resize는 Controller–ncurses PTY 회귀에 있다. 실제 제품에서 요청 Pending, 키 입력·Resize, 주기 측정이 중첩된 세부 시점 증거가 부족하다. |
| REGISTRY · 발표 대상 탐색 | PASS | 초기 화면에 4/4 Ready가 표시됐다. Linux 쪽 Codex·Chrome을 탐색했고, Ready 표시와 실제 실행 후 Running을 각각 확인했다. 제품의 발표용 실제 실행 조합은 Codex와 Chrome이다. |
| REGISTRY · 세부 판정·기본 실패 | NOT TESTED | Run 직전 최신 결과의 `Presence`·`Executable`·`Runtime`과 유효 경로를 각각 검증하고, 격리 환경에서 기본 실패 사유 및 이전 Ready 사용 차단까지 확인할 실제 기록이 부족하다. 탐색 재검증·실패 복구에 대한 Controller 자동 회귀가 있다. |
| RUN · 실제 GUI 및 동시 실행 | PASS | Codex CLI가 별도 xterm에, Chrome이 별도 GUI 창에 표시됐고 두 프로그램의 동시 Running을 관측했다. 최종 시작 페이지는 Google 메인 페이지였다는 PR #54 스모크 보고가 있다. |
| RUN · 독립 실행 환경·실제 실패 | NOT TESTED | XDG 분리와 후속 Codex의 `CODEX_HOME` 사용을 확인했다. 초기 로그인 정보 격리, Agent 입력 분리 및 Chrome 전용 프로필 검사의 전체 전후 증거와 격리 환경에서의 실제 실행 실패 전달을 확인할 기록이 부족하다. |
| CGROUP · 실제 소속 | PASS | 초기 사례에서 systemd `ControlGroup`과 `/proc/<PID>/cgroup`을 대조해 Agent/App의 별도 관리 scope 및 하위 프로세스 소속을 확인했다. 대표 PID는 Codex main `99029`, xterm `99028`, Chrome main `99297`이며 Chrome `StartTimeTicksSinceBoot`는 `16845381`이다. |
| CGROUP · 동일성·이탈·외부 비교 | NOT TESTED | 제품이 확인한 모든 PID/start time의 완전한 대조, 외부 비교 PID의 독립 소속 및 통합 제품의 실제 이탈 후 재편입 증거가 부족하다. Codex main 후속 조회 실패에서는 종료 여부를 확정할 수 없었다. |
| WEIGHT · 프리셋·Custom 커널 적용 | PASS | 실행 중 프리셋과 Custom 정책 적용을 실제 커널 값으로 확인했다. 정책별 관측은 아래 표에 있고, 최종 후보의 65:35 값은 종료 후 수집에서 확인했다. |
| WEIGHT · Apply 전·Cancel/Esc 경계 | NOT TESTED | PR #54 스모크는 Cancel 후 기존 정책 유지와 Apply 후 적용을 보고했다. PTY가 편집·취소 동작을 검증했다. Apply 전 편집과 Cancel/Esc 각각의 커널 전후 값 및 Pending 시각을 대조할 실제 기록은 부족하다. |
| MONITOR · CPU·메모리·빈 그룹 | PASS | 초기 후보의 실제 scope `cpu.stat` 변화량, `memory.current`와 UI 집계를 대조했다. Unknown에서 점유 scope 측정을 유지했고 빈 그룹에서 집계가 제거되며 Share가 `Idle / N/A`로 표시됐다. |
| MONITOR · 초기·조회 실패 상태 | NOT TESTED | 실제 첫 유효 샘플의 `Warm-up`과 격리된 조회 실패 시 `Unavailable` 전환에 대한 시점 증거가 부족하다. 마지막 Stop 뒤 Unavailable에서 회복하는 경로는 수정 후 자동 회귀에 있다. |
| LIFE · 기본 자연 종료·선택 Stop·전체 종료 | PASS | Codex와 Chrome의 자연 종료, Chrome 선택 Stop과 다른 Codex의 Running 유지, Unknown Codex의 잔여 프로세스 정리, Stop All and Exit를 관측했다. 종료 후 개별 scope는 제거됐고 빈 그룹의 Monitor 집계가 사라졌다. |
| LIFE · 회수·프로필·외부 보호 | NOT TESTED | 각 직접 자식의 회수, 전용 프로필 제거, 선택 Stop 전후 다른 인스턴스의 PID/start time 대조와 외부 비교 PID·검증 파일의 전후 보존 증거가 부족하다. 아래 두 잔여 결함의 최종 호스트 재현도 미확인이다. |
| CONTROLLER · 기본 동작·중복 실행·초기화 실패 | PASS | TUI에 요청과 종료 상태가 표시됐다. 중복 실행을 차단했고, 실제 D-Bus 초기화 실패에서 오류와 종료 코드가 보고됐다. 정상·오류 종료의 터미널 복원, 잠금 해제와 프로세스 정리를 확인했다. |
| CONTROLLER · Pending·세부 오류 경로 | NOT TESTED | 실제 Pending 중 입력·Resize·측정의 동시 유지와 일부 요청/조회 실패에서의 오류 전달, 성공 게시 방지 조건은 호스트 증거가 부족하다. 해당 집중 회귀는 대체 백엔드에서 수행됐다. |
| DEMO · 핵심 경로 수행 | PASS | 실제 제품에서 Run, Weight, Monitor, 선택 Stop, 재실행과 Stop All and Exit를 수행했다. #24에서 사용할 통합 제품 버전을 확보했다. |
| DEMO · 단일 세션의 전체 공식 절차 | NOT TESTED | 한 연속 세션에 시작·종료 시각, 두 창, PID/start time·scope, 커널 가중치, Monitor 및 종료·외부 보존 증거를 모두 연결한 기록이 부족하다. |

UI가 한 차례 터미널 출력을 멈춘 상태에서 `Ctrl+Q`로 복구됐다. XON/XOFF가 원인일 가능성이 높으며, 원인과 Controller 관련 여부는 미확정이다.

공개 계약에서 Ready는 최신 탐색 결과이며 Running은 검증된 메인 PID/start time과 실제 scope 소속을 요구한다. Controller의 요청 수락·진행·완료는 별도 상태다. Monitor는 Lifecycle이 제공한 확인된 관리 scope를 집계하므로 메인 PID가 Unknown이어도 소유·점유가 확인된 scope를 측정할 수 있다. 직접 자식의 회수 책임은 Process Manager에 있다. [Registry](../include/application_registry.h) · [Controller View](../include/controller_view.h) · [Process Manager](../include/process_manager.h) · [App Scope](../include/app_scope.h) · [Lifecycle](../include/lifecycle_manager.h) · [Monitor](../include/monitor.h)

## WEIGHT 및 MONITOR 원시 관측값

| 적용 정책 | Agent `cpu.weight` | App `cpu.weight` |
| --- | ---: | ---: |
| Balanced | 100 | 100 |
| Weight to App | 100 | 400 |
| Weight to Agent | 400 | 100 |
| Custom 50:50 | 250 | 250 |
| Custom 60:40 | 300 | 200 |
| Custom 65:35 | 325 | 175 |

Custom 65:35의 325/175는 최종 후보 종료 후 수집에서도 확인했다. 정책별 관측 출처는 사용자 제공 터미널 출력과 PR #54 실측 요약이다. [PR #54](https://github.com/sys-arg/arg-ubuntu/pull/54)

초기 통합 후보 `aab460e`에서 약 3.06초 간격으로 읽은 대표 사례다. 양쪽 scope 메모리를 MiB로 환산한 값이 UI와 일치했다.

| 관측·계산 항목 | Agent | App |
| --- | ---: | ---: |
| scope 메모리 | 1172.2 MiB | 933.1 MiB |
| `cpu.stat usage_usec` 시작 → 끝 | `10481767` → `10481767` | `15838381` → `15840305` |
| Δ`usage_usec` | 0 µs | 1924 µs |
| 계산 CPU Usage | 0.0% | 약 0.063% |
| CPU Usage UI 표시 | 0.0% | 0.1% |
| 관측 CPU Share | 0% | 100% |

커널 수집과 TUI의 샘플 구간은 정확히 일치하지 않았다. CPUWeight는 커널 정책값이고 CPU Share는 관측 구간의 CPU 사용량 비율이다. 이 대조는 #23 기능 정확성의 증거다. [#24 성능 측정](https://github.com/sys-arg/arg-ubuntu/issues/24)

## LIFE 및 CONTROLLER 실제 관측

- 2026-12-07 00:40:18 KST, Chrome 선택 Stop 전에 초기 후보의 Codex가 `Unknown`으로 전환됐다. Codex scope에는 PID `99209`와 `100577`이 남아 `populated=1`이었고 Monitor는 `0 running / 1 monitored`를 표시했다. 최초 Codex main 소멸 원인은 미확정이다.
- 01:00경 KST, Unknown Codex에 선택 Stop을 요청했다. 완료 후 두 잔여 PID가 관측되지 않았고 Codex scope가 제거됐다. Agent·App·부모 slice 모두 `populated=0`이었고 Monitor는 `0 running / 0 monitored`, CPU Share는 `Idle / N/A`를 표시했다.
- 중복 실행의 사용자 제공 출력은 `arg: Controller lock is already held by another ARG session.`과 `SECOND_ARG_EXIT=1`이었다. 첫 Controller PID `102544`가 유지됐다.
- 존재하지 않는 시험용 Unix 소켓으로 `DBUS_SESSION_BUS_ADDRESS`를 지정한 실제 실행에서 `arg: Cannot initialize Cgroup Manager: No such file or directory (errno 2).`와 `ERROR_PATH_EXIT=1`을 관측했다. 터미널 설정의 전후 diff가 비어 있었고 ARG 프로세스와 Controller lock 보유자가 없었다. 정상 종료에서도 터미널 복원과 잠금 해제를 확인했다.

## 최종 후보 종료 증거

사용자 제공 터미널 출력의 HEAD는 `7a48daf4a13faddaf0768221a540aa69ce7c64a6`, `EvidenceUTC`는 `2026-12-06T17:09:54.082712965Z`였다. `ARG_EXIT=0`을 기록했고 ARG 프로세스와 개별 관리 scope가 없었다.

| Unit | `cpu.weight` | `cgroup.events` | `cgroup.procs` |
| --- | ---: | --- | --- |
| `arg-agent.slice` | 325 | `populated=0` | 비어 있음 |
| `arg-app.slice` | 175 | `populated=0` | 비어 있음 |
| `arg.slice` | 미기록 | `populated=0` | 비어 있음 |

기존 빈 slice 세 개는 유지했다. 프로세스 잔류 판정에는 점유, 프로세스 목록과 Unit 상태를 함께 사용했다. 부모 slice의 `memory.current` 잔여 계정값은 단독으로 프로세스 잔류를 판단할 근거가 부족하다. [PR #54 종료 요약](https://github.com/sys-arg/arg-ubuntu/pull/54)

## 리뷰와 알려진 결함

초기 후보 `aab460e` 대상 독립 리뷰는 Request Changes(P1 0건, P2 3건, P3 1건)였다. `3977d22`에서 아래 네 건을 수정했다. 작성자 보고에서 각 재현 테스트는 수정 전에 실패했고 수정 후 통과했다. PR #54의 GitHub 승인에는 재실행 결과가 첨부되지 않았고 최종 수정 SHA 대상 별도 독립 재리뷰는 미수행이다. [통합 변경 기록](PR-pending-22.md#최종-독립-리뷰-대응) · [PR #54 본문](https://github.com/sys-arg/arg-ubuntu/pull/54) · [PR #54 승인](https://github.com/sys-arg/arg-ubuntu/pull/54#pullrequestreview-6212935116)

| 리뷰에서 재현된 문제 | 수정 후 작성자 회귀 |
| --- | --- |
| P2 · Exit 검증 실패 시 TUI까지 종료 | 검증 오류 표시, 입력·Resize 유지, 조건 복구 후 Exit 확인 |
| P2 · Stop All 대상별 실패 사유 누락 | 현재 요청의 대상별 결과·실행 ID·errno 표시 확인 |
| P2 · 마지막 Stop 후 Monitor 복구 실패 | 일시 조회 실패 뒤 빈 그룹과 `Idle / N/A` 복구 확인 |
| P3 · 선택 Stop 즉시 거절 사유 누락 | 해당 요청의 실패 단계·errno 게시 확인 |

| 사례 | 판정 | 증거와 영향 |
| --- | --- | --- |
| LIFE · 일부 Stop 기한 만료 후 `Stopping` 잔존 | FAIL | PR #53 독립 회귀에서 원래 Unit이 inactive/MISSING일 때 재현됐다. 최종 통합의 알려진 결함이며 실제 최종 호스트 재현은 `NOT TESTED`다. |
| LIFE · 새 Stop All에 이전 선택 Stop 실패 혼입 | FAIL | PR #53 독립 회귀에서 새 배치 내 종료·정리가 끝나도 실패가 잘못 집계됐다. 최종 통합의 알려진 결함이며 실제 최종 호스트 재현은 `NOT TESTED`다. |
| BUILD · 첫 전체 자동 회귀의 프로필 정리 테스트 | FAIL | Lifecycle 프로필 정리 테스트가 한 차례 타임아웃됐다. 원인은 미확정이다. 같은 사례의 단독 재실행과 전체 재실행은 통과했다. |

위 `FAIL`의 재현 위치는 PR #53 독립 회귀 또는 PR #54 작성자 자동 회귀다. 기본 제품 종료 경로는 실제 인수 표의 해당 행을 따른다. [PR #53 독립 재리뷰](https://github.com/sys-arg/arg-ubuntu/pull/53#pullrequestreview-6211337433) · [PR #54 잔여 문제](https://github.com/sys-arg/arg-ubuntu/pull/54)

## 2026-12-18 종료 결함 후속 수정

[Issue #57](https://github.com/sys-arg/arg-ubuntu/issues/57)에서 위 두 Lifecycle FAIL의 재현 사례를 보완했다. 이 절은 앞선 12월 7일 제품 인수의 판정과 관측 기록을 대체하지 않는다.

- inactive/MISSING Unit에서 Stop 만료 후 Stopping이 남는 문제를 수정했다. 메인이 살아 있으면 Unknown, 종료·정리는 미확정으로 유지하며 과거 STOP/ETIMEDOUT을 보존한다. Unit 조회 도중 기한이 지나는 경우도 회귀에 포함했다.
- 이전 선택 Stop의 정리 실패가 새 Stop All에 혼입되는 문제를 수정했다. 새 배치의 정리 결과·기한을 분리하고, 기존 Stop 실패 이력과 진행 중 요청의 기한·중복 전송 방지를 유지한다.
- Ubuntu 24.04.5 ARM64 컨테이너 일반 사용자에서 수정 전 두 재현 테스트의 실패와 수정 후 통과를 확인했다. Unit/cgroup과 일시적인 프로필 정리 EBUSY는 fixture이며 실제 fork·pidfd·지정 reaper를 사용한다. 새 수정본의 실제 GUI·systemd/cgroup 인수는 미실행이다.
- PR #56에서 기록한 UTM ARM64 Registry 단언 실패는 같은 아키텍처의 컨테이너에서 재현되지 않았다. 기존 Registry 회귀는 통과했으며 제품 코드나 Ready 조건을 변경하지 않았다. UTM 원본 로그 조회는 게스트 에이전트 부재·SSH 인증 제한 및 화면 도구 오류로 수행하지 못했다. 원인은 미확정이다.
- 프로필 정리 회귀의 간헐적 타임아웃, 실제 인수의 NOT TESTED 항목과 최종 독립 리뷰는 계속 남는다. 이번 수정으로 전체 인수 완료를 선언하지 않는다.

## Issue #23 완료 조건과 #24 전달

| #23 MVP 완료 조건 | 증거 범위 |
| --- | --- |
| 발표 대상 Agent·App의 실제 관리 그룹 실행 | Codex·Chrome의 창, 동시 Running과 실제 Agent/App scope를 확인했다. |
| CPUWeight 변경과 Monitor 실측 대조 | 정책별 `cpu.weight`와 Monitor의 실제 CPU·메모리 카운터 대조를 각각 확인했다. |
| 기본 실행·종료 및 Controller–TUI 재현 | 기본 조작과 핵심 종료 경로를 확인했다. 공식 DEMO 전체를 한 세션에서 입증할 증거는 부족하다. |
| #24 실제 성능 측정용 환경 확보 | WSLg 일반 사용자 환경과 측정에 사용할 통합 제품을 확보했다. 제품 기준은 `1667fcc060f4b2cc597f73b61de9fe5fa3bce910`이다. |
| 환경·절차·실제 결과·증거 기록 및 잔여 항목 구분 | 재현 절차와 준비 기록을 보존했고, 후보별 실제 인수와 자동 검증 및 실패·미검증·후속 항목을 기록했다. |

핵심 기능과 측정 환경의 증거는 확보했다. #23 전체 인수를 확인하려면 최신 Registry의 기본 실패와 실제 Run 실패 전달, 실행 환경 격리와 PID/start time 대조, 실제 Pending·상태 갱신, 각 종료 방식의 직접 자식 회수·전용 프로필 정리·외부 PID 및 파일 보존, 단일 세션 DEMO의 증거가 추가로 필요하다. 발표 App이 scope를 이탈하면 재편입과 실제 소속도 확인해야 한다. [Issue #23](https://github.com/sys-arg/arg-ubuntu/issues/23) · [Issue #46](https://github.com/sys-arg/arg-ubuntu/issues/46)

`DEFERRED` 항목은 자동 설치와 복잡한 설치 승인·인증·재시도·부분 완료, 지원 프로그램 전체 조합, Keep Programs 및 재실행 복구, 복잡한 예외 조건과 추가 GUI 환경이다. [Issue #45 검증 범위](https://github.com/sys-arg/arg-ubuntu/issues/45#issuecomment-7350317531) · [Issue #46 후속 범위](https://github.com/sys-arg/arg-ubuntu/issues/46)

통합 제품은 #24 담당 B에게 전달할 수 있다. CPU 경합, App 평균/P95 응답 지연, Agent 처리량, 유휴 CPU 활용과 Controller 오버헤드의 벤치마크 도구·실측은 #24에서 다룬다. 같은 Linux 계정의 실제 인수와 성능 실험은 순차 실행한다. [Issue #24](https://github.com/sys-arg/arg-ubuntu/issues/24)
