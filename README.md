# ARG · Agent Resource Governor

경북대학교 ELEC462 시스템 프로그래밍 15팀 프로젝트입니다. ARG는 C11로 작성한 Ubuntu 터미널 프로그램입니다. AI 코딩 에이전트와 데스크톱 앱을 함께 실행할 때 두 그룹의 CPU 우선순위를 조절합니다. 예를 들어 Codex가 컴파일을 수행하는 동안 Chrome의 응답을 우선하고, 두 그룹의 사용량을 한 화면에서 확인할 수 있습니다.

- **Run** — 설치된 프로그램을 찾아 Codex CLI를 독립 xterm에서, Google Chrome을 전용 프로필로 실행합니다.
- **Weight** — Balanced, App 우선, Agent 우선 또는 Custom을 선택하고 커널에 적용된 값을 확인합니다.
- **Monitor** — 그룹별 실행 수, 측정 중인 scope 수, CPU 사용량과 메모리를 표시합니다.
- **Stop / Exit** — 선택한 관리 인스턴스를 종료하거나, 관리 프로그램 종료와 정리 확인 후 ARG를 닫습니다.

## 지원 환경

Ubuntu 24.04 LTS 일반 사용자 세션과 systemd User Manager, 사용자 D-Bus, CPU controller가 활성화된 cgroup v2가 필요합니다. 개발·빌드·C 및 PTY 테스트는 GUI 없이 실행할 수 있습니다. ARG에서 두 프로그램을 시연하려면 활성 Ubuntu GUI 세션의 터미널에서 실행하세요. 통합 검수는 UTM Ubuntu ARM64의 X11 세션에서 수행했습니다.

| 프로그램 | 설치 탐색 예 | ARG 실행 조건 |
| --- | --- | --- |
| Codex CLI | PATH의 `codex`, `~/.local/bin/codex`, 공식 standalone 경로 | Linux 설치본, xterm, 연결 가능한 X11 또는 XWayland |
| Google Chrome | PATH의 `google-chrome-stable` 또는 `google-chrome`, `/opt/google/chrome/` | Linux 설치본, 연결 가능한 X11 또는 Wayland |
| Claude Code · VS Code | 기존 Linux 설치 탐색 | 탐색 결과만 표시 |

Codex CLI 자체는 일반 터미널에서도 사용할 수 있습니다. ARG에서 Codex를 실행할 때는 독립 xterm을 열기 때문에 X11 연결이 필요합니다. [Run 안내 변경 기록](docs/PR65.md)

## 빌드 및 실행

Ubuntu 터미널에서 빌드 의존성을 설치합니다. `sudo`는 시스템 패키지 설치에만 사용하고 ARG는 일반 사용자로 실행하세요.

```bash
sudo apt update
sudo apt install build-essential git pkg-config libsystemd-dev libncurses-dev \
  libarchive-dev libcurl4-openssl-dev libssl-dev libjson-c-dev
```

시연에 필요한 프로그램을 미리 설치합니다. X11 시연에는 xterm과 `xdpyinfo`가 필요합니다. Wayland 연결 확인에 `wayland-info`가 필요한 경우 Ubuntu의 `wayland-utils` 패키지를 사용합니다.

```bash
sudo apt install xterm x11-utils
```

- Ubuntu 게스트 안에 Codex CLI를 설치합니다. 새 프로젝트 작업에 Codex를 사용하려면 Codex 창에서 인증을 마칩니다. [Codex CLI 공식 설치 안내](https://learn.chatgpt.com/docs/codex/cli)
- 평가 환경의 CPU 아키텍처에 맞는 Google Chrome Linux 설치본을 준비합니다. [Google Chrome 공식 배포 페이지](https://www.google.com/chrome/)

제출용 `main`을 복제하거나 Release 소스를 푼 뒤, `Makefile`이 있는 디렉터리에서 실행합니다. 개발 중인 사본을 사용하는 경우 아래의 검증 커밋을 참고하세요.

```bash
git clone https://github.com/sys-arg/arg-ubuntu.git
cd arg-ubuntu
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make
./arg --help
./arg
```

새로 빌드하려면 `make clean && make`를 실행합니다. 이미 소스를 받아 둔 경우 저장소 루트에서 `pkg-config` 확인부터 시작하면 됩니다. `./arg --help`의 예상 출력은 `Usage: arg [--help]`입니다.

## 데모 · UTM에서 확인한 실행 흐름

위·아래 방향키로 선택하고 Enter로 실행합니다. Esc 또는 화면의 **Back**으로 돌아갑니다.

1. **Run → Agent → Codex CLI**를 선택합니다. 별도 `ARG Codex` 창이 열리고 방향키 입력이 해당 창에서 동작합니다.
2. **Run → App → Google Chrome**을 선택합니다. Chrome 창이 열리면 ARG의 `Active Programs`가 2가 됩니다.
3. **Weight → Weight to App**을 선택합니다. Agent 20% / App 80%와 적용값 100/400을 확인합니다. Custom에서는 좌·우로 비율을 바꾸고 **Apply**를 선택합니다.
4. **Monitor → All Groups**에서 각 그룹이 `1 running / 1 monitored`로 집계되는지 확인합니다.
5. **Stop**에서 Chrome 인스턴스를 선택하고 **Stop Instance**를 확정합니다. Chrome이 종료되고 Codex는 계속 실행됩니다. Chrome을 다시 실행한 뒤 브라우저 창을 닫아도 ARG가 종료를 감지합니다.
6. Chrome을 한 번 더 실행한 뒤 **Exit → Stop All and Exit**를 선택합니다. 관리 프로그램 종료를 확인한 뒤 셸로 돌아옵니다.

실제 화면에서 옮긴 일부 출력입니다.

```text
Weight to App (Applied) | Active Programs: 2
Agent 20% / App 80%
Weight request: Succeeded
Agent applied: 100
App applied: 400
```

실제 UTM 시연에서는 위 순서로 두 창의 동시 실행, 커널 가중치 변경, 선택 종료, 재실행·자연 종료, 전체 종료를 확인했습니다. 전체 종료 코드는 0이었고 기존 외부 시험 프로세스와 파일은 유지됐습니다. [UTM 관측 기록과 검증 범위](https://github.com/sys-arg/arg-ubuntu/blob/0fb2e6309560d6a62d232ee423c8a78b8ff2ee23/docs/acceptance-tests.md#2026-12-19-utm-제출-후보-실제-인수)

## 실행이 막힐 때

| 표시 또는 증상 | 확인할 내용 |
| --- | --- |
| `Not installed` | Codex CLI 또는 Google Chrome을 선택하면 `Manual Setup Required`에서 공식 설치 링크를 확인할 수 있습니다. 설치 후 Ubuntu 데스크톱의 터미널에서 ARG를 다시 실행합니다. |
| `Installed / Not ready` 또는 `GUI unavailable` | 설치 파일은 발견됐습니다. tty나 GUI 연결 없는 SSH에서 실행했다면 Ubuntu 데스크톱의 터미널에서 다시 실행합니다. 상세 메시지에 따라 xterm, `xdpyinfo` 또는 `wayland-info`와 연결 상태를 확인합니다. |
| `Installation unknown / Not ready` | 설치 여부를 확인할 수 없습니다. 상세 진단의 경로와 접근 권한을 확인한 뒤 다시 탐색합니다. Stop 화면의 `Unknown`은 관리 프로그램의 현재 상태를 확정할 수 없다는 뜻입니다. |
| User Manager·D-Bus 초기화 실패 | 일반 사용자 로그인 세션에서 `systemctl --user show -p Version`으로 연결을 확인합니다. `stat -fc %T /sys/fs/cgroup`의 cgroup v2 출력은 `cgroup2fs`입니다. |
| Controller lock 보유 메시지 | 같은 사용자 계정에서 먼저 실행한 ARG를 사용하거나 그 창에서 정상 종료한 뒤 다시 실행합니다. |
| `Request: Busy` | 상태가 갱신된 뒤 다시 시도합니다. 실패가 계속되면 Activity Log의 사유를 확인합니다. |

## 구조와 검증

ncursesw 화면은 [Controller](src/controller.c)에 사용자 요청을 전달하고 상태를 표시합니다. Controller는 [설치 탐색](src/application_registry.c) 결과로 프로그램을 실행하고, systemd User Manager의 관리 scope에서 프로세스와 자원을 관찰합니다. 그룹의 `cpu.weight`는 CPU 경합 시 상대 우선순위를 정합니다. Monitor의 CPU Usage에서 100%는 논리 CPU 하나에 해당하고, Observed CPU Share는 관측 구간의 두 그룹 사용량 비율입니다. [CPUWeight 정책](docs/cpu-policy.md) · [생명주기와 종료](docs/lifecycle-management.md) · [Controller 통합](docs/PR54.md)

검증한 제품 커밋은 `cb4d3b5`입니다. Ubuntu 24.04 ARM64 컨테이너에서 클린 빌드, C 테스트 실행 파일 17종, PTY 29건과 Help가 통과했습니다. 개발 회귀를 재현할 때는 Python 3를 설치하고 별도 개발 사본을 사용하세요. [빌드 검수 기록](https://github.com/sys-arg/arg-ubuntu/blob/190d360b83a483a698ad18a4268cd2b3e81fe737/docs/build-verification.md) · [검증 커밋의 개발 테스트](https://github.com/sys-arg/arg-ubuntu/tree/cb4d3b5cac1edb976bb855b390bd2ee177af6de4/tests)

```bash
# 별도 작업 디렉터리에서 개발 테스트가 포함된 검증 커밋 준비
git clone -b dev https://github.com/sys-arg/arg-ubuntu.git arg-ubuntu-dev
cd arg-ubuntu-dev
git switch --detach cb4d3b5cac1edb976bb855b390bd2ee177af6de4
sudo apt install python3
make clean && make
make -f tests/Makefile test
```

## 성능 평가

CPU 경합과 유휴 시 자원 활용을 확인한 메커니즘 실험은 Phase A에 기록했습니다. 아래는 이전 제품 커밋 `1667fcc`를 실제로 실행한 UTM Ubuntu 24.04.4 ARM64 예비 결과입니다. 같은 논리 CPU 두 개에서 정책별 유효 시행 1회(30초), Chrome 클릭 37개씩을 비교했습니다. [Phase A 메커니즘 실험](https://github.com/sys-arg/arg-ubuntu/blob/fe18f26106d1f67d64845056b161c7da7a4db68b/docs/benchmark.md#phase-a-실측-결과) · [UTM 제품 측정](https://github.com/sys-arg/arg-ubuntu/blob/fe18f26106d1f67d64845056b161c7da7a4db68b/docs/benchmark.md#utm-핵심-정책-비교-결과)

| 정책 | App CPU 비중 | Chrome 평균 / P95 | Agent GCC 완료 수 |
| --- | ---: | ---: | ---: |
| ARG 미적용 | 미수집 | 3.91 / 18.30 ms | 70 |
| Balanced | 50.51% | 4.66 / 16.80 ms | 72 |
| App 우선 | 79.73% | 2.60 / 9.90 ms | 22 |

App 우선 시행에서 Balanced보다 Chrome P95가 낮아졌고 같은 시간에 완료한 GCC 작업도 줄었습니다. Chrome 지연은 클릭 처리 시작부터 다음 프레임 콜백까지입니다. UTM의 150 ms 지연 주입 검증은 통과하지 못했고 공식 반복 측정과 독립 검증은 남아 있습니다. [성능평가 PR #56](https://github.com/sys-arg/arg-ubuntu/pull/56)

## 알려진 한계

- GUI 없이 ARG에서 Agent를 실행하는 기능, 자동 설치, **Keep Programs**와 재실행 복구, Claude Code·VS Code 실행은 후속 범위입니다. [MVP 범위](https://github.com/sys-arg/arg-ubuntu/issues/46)
- 종료 관련 두 결함은 PR #58에서 수정했습니다. 최신 UTM에서 일반 종료 경로와 Registry 테스트는 통과했습니다. 과거 Registry 단언 실패의 원인, 강제 종료 예외의 실제 VM 재현, Monitor와 커널의 정밀한 동시 샘플 대조는 미확정입니다. UTM 시연 중 App 가중치 변경과 선택 Stop은 최초 Busy 뒤 재시도로 성공했습니다. [종료 수정](docs/PR58.md) · [UTM 검증 결과](https://github.com/sys-arg/arg-ubuntu/pull/67)

## 팀원

| 팀원 | 담당 |
| --- | --- |
| [봉기 · bbong8](https://github.com/bbong8) | cgroup·CPUWeight, 프로그램 실행·생명주기, 제출 통합 |
| [peter101802](https://github.com/peter101802) | 설치 탐색, 상태 저장, 성능 평가 |
| [남준우 · NamJoonwoo](https://github.com/NamJoonwoo) | TUI·Monitor·Controller 통합, 제품 인수 |

[라이선스](LICENSE)
