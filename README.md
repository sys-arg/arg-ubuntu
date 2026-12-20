# ARG · Agent Resource Governor

**Ubuntu에서 AI 코딩 에이전트와 데스크톱 앱의 CPU 우선순위를 조절하는 터미널 프로그램**

경북대학교 ELEC462 시스템 프로그래밍 · 15팀 · C11 · 제품 C 코드 11,869줄 · [최신 제출 소스](https://github.com/sys-arg/arg-ubuntu/tree/main)

## 프로젝트 개요

> **Linux의 계층형 cgroup과 상대적 CPU 가중치 제어를 활용하면, 로컬 AI 코딩 에이전트의 작업 처리 성능을 유지하면서 일반 사용자 애플리케이션의 응답성을 효과적으로 보호할 수 있는가?**

ARG는 Codex CLI와 Chrome을 cgroup v2의 Agent 그룹과 App 그룹으로 나누어 관리합니다. 두 프로그램이 CPU를 놓고 경쟁할 때 **Weight to App**을 선택하면 Chrome 쪽에 더 큰 가중치를 줄 수 있습니다. 두 그룹의 가중치를 바꿔 가며 같은 30초 동안 Chrome의 클릭 지연과 Codex가 완료한 GCC 컴파일 수를 함께 측정했습니다.

[핵심 기능](#핵심-기능) · [빌드 및 실행](#빌드-및-실행) · [시연 순서](#사용-방법) · [프로젝트 구조](#프로젝트-구조) · [시스템 프로그래밍 구현](#코드-규모와-시스템-프로그래밍-구현) · [성능 평가](#성능-평가) · [팀원](#팀원)

## 실행 화면 미리보기

UTM의 Ubuntu에서 ARG로 Codex CLI와 Chrome을 실행한 뒤 **Monitor → All Groups**를 연 화면입니다.

![ARG의 실시간 모니터. Agent와 App에 각각 실행 1개와 측정 중인 scope 1개가 표시되고, 그룹별 CPU 사용률과 메모리 사용량이 보입니다.](https://raw.githubusercontent.com/sys-arg/arg-ubuntu/363ad2824904eb79169b65d29461372e472dee90/docs/images/arg-monitor.png)

이 세션의 **Configured Weight Ratio**는 Agent 77%, App 23%입니다. **Observed CPU Share**는 각 그룹이 최근 측정 구간에 실제로 사용한 CPU 시간의 비율입니다.

## 핵심 기능

**6개 기능**을 시연할 수 있습니다. 프로그램을 설치하기 전에도 첫 번째 기능인 환경 진단을 확인할 수 있습니다.

| 기능 | 어디에서 | 확인할 수 있는 결과 |
| --- | --- | --- |
| 1. 설치·실행 환경 진단 | Run → Agent 또는 App 목록 | 프로그램을 실행하기 전에 설치 경로와 준비 상태를 확인합니다. GUI 연결이 없으면 원인을 표시하고, 미설치 Codex·Chrome을 선택하면 공식 설치 방법을 안내합니다. [설치 탐색](src/application_registry.c) |
| 2. 관리 프로그램 실행 | Run → Agent → Codex CLI 또는 App → Google Chrome | Codex는 독립 xterm, Chrome은 전용 프로필을 사용하는 창으로 열립니다. ARG는 실행한 프로그램을 해당 그룹의 systemd scope에서 추적합니다. |
| 3. CPU 우선순위 설정 | Weight | Balanced, App 우선, Agent 우선 또는 Custom을 적용합니다. App 우선에서는 커널에 적용된 Agent/App 가중치 100/400을 확인할 수 있습니다. |
| 4. 실시간 자원 모니터링 | Monitor → All Groups 또는 개별 그룹 | 실행 수, 측정 중인 scope 수, CPU 사용률과 메모리를 확인합니다. All Groups에서는 가중치 변경 전후 두 그룹이 사용한 CPU 시간의 비율도 비교할 수 있습니다. |
| 5. 인스턴스 선택 종료 | Stop → 대상 선택 → Stop Instance | 선택한 실행 인스턴스만 종료합니다. Chrome을 선택하면 Chrome 창은 닫히고 Codex와 ARG는 계속 사용할 수 있습니다. |
| 6. 세션 전체 정리 및 종료 | Exit → Stop All and Exit | 관리 중인 프로그램 전체의 종료와 정리를 확인한 뒤 ARG가 터미널을 복원하고 셸로 돌아갑니다. 정리가 일부만 끝나면 화면에 남은 상태를 표시해 재시도할 수 있습니다. [생명주기와 종료](docs/lifecycle-management.md) |

## 빌드 및 실행

### 1. Ubuntu 환경 준비

Ubuntu 24.04 LTS에서 GCC, GNU Make와 개발 라이브러리를 설치합니다. 빌드와 Help 확인은 GUI 없이도 가능합니다.

```bash
sudo apt update
sudo apt install build-essential git pkg-config libsystemd-dev libncurses-dev \
  libarchive-dev libcurl4-openssl-dev libssl-dev libjson-c-dev
```

### 2. 저장소 복제 및 빌드

```bash
git clone https://github.com/sys-arg/arg-ubuntu.git
cd arg-ubuntu
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make
./arg --help
```

`make`가 저장소 루트에 `arg` 실행 파일을 만듭니다. Help의 예상 출력은 `Usage: arg [--help]`입니다. Release 소스를 받은 경우 `Makefile`이 있는 디렉터리에서 `pkg-config` 확인부터 시작하세요. 클린 빌드 명령은 `make clean && make`입니다.

### 3. Codex와 Chrome 준비

두 창을 함께 시연하려면 Ubuntu 게스트 안에 **Codex CLI**와 아키텍처에 맞는 **Google Chrome**을 설치하세요. Codex 공식 설치기에는 `curl`, Codex 창을 여는 데는 `xterm`, X11 연결 확인에는 `xdpyinfo`가 필요합니다. Wayland 진단용 `wayland-info`는 `wayland-utils` 패키지가 제공합니다. [Codex CLI 설치 안내](https://learn.chatgpt.com/docs/codex/cli) · [Chrome 공식 배포 페이지](https://www.google.com/chrome/)

```bash
sudo apt install curl xterm x11-utils
```

### 4. 일반 사용자로 실행

Ubuntu 데스크톱에 로그인한 뒤 **그 데스크톱의 터미널**에서 실행하세요. ARG는 사용자 세션의 systemd User Manager, 사용자 D-Bus, CPU controller가 활성화된 cgroup v2를 사용합니다.

```bash
./arg
```

첫 화면에서 **Run**을 열어 설치 상태를 확인합니다. 미설치 프로그램을 선택하면 공식 설치 안내가 표시됩니다. Codex로 실제 작업을 하려면 열린 Codex 창에서 인증을 마치세요.

### 지원 환경

| 프로그램 | 설치 탐색 예 | ARG 실행 조건 |
| --- | --- | --- |
| Codex CLI | PATH의 `codex`, `~/.local/bin/codex`, 공식 standalone 경로 | Linux 설치본, xterm, 연결 가능한 X11 또는 XWayland |
| Google Chrome | PATH의 `google-chrome-stable` 또는 `google-chrome`, `/opt/google/chrome/` | Linux 설치본, 연결 가능한 X11 또는 Wayland |
| Claude Code · VS Code | 기존 Linux 설치 탐색 | 탐색 결과만 표시 |

Codex CLI 자체는 일반 터미널에서도 사용할 수 있습니다. ARG에서 Codex를 실행할 때는 독립 xterm을 열기 때문에 X11 연결이 필요합니다. [Run 안내 변경 기록](docs/PR65.md)

## 사용 방법

위·아래 방향키로 메뉴를 고르고 **Enter**로 실행합니다. **Esc** 또는 **Back**으로 이전 화면에 돌아갑니다. 아래 순서는 UTM Ubuntu ARM64의 X11 세션에서 확인했습니다.

1. **Run → Agent → Codex CLI**를 선택합니다. 별도 `ARG Codex` 창이 열리고 방향키 입력이 해당 창에서 동작합니다.
2. **Run → App → Google Chrome**을 선택합니다. Chrome 창이 열리면 ARG의 `Active Programs`가 2가 됩니다.
3. **Monitor → All Groups**를 엽니다. 각 그룹에 `1 running / 1 monitored`가 표시되면 같은 두 프로그램을 계속 실행해 두세요. 두 그룹이 CPU를 사용하는 동안 약 10초가 지나면 `Baseline ready`가 표시됩니다.
4. **Weight**에서 현재와 다른 가중치를 선택합니다. 예를 들어 **Balanced → Weight to App**으로 바꾸면 커널 적용값은 Agent/App 100/100에서 100/400이 됩니다. **Monitor → All Groups**로 돌아가 약 10초 기다리면 `Before`와 `After`에 각각 측정 시간, 두 그룹의 CPU 시간 비율, 적용 가중치가 표시됩니다. 각 비율의 분모는 해당 구간에 두 그룹이 사용한 CPU 시간의 합입니다. 변경 시점을 걸친 표본은 제외합니다. 두 그룹 모두 유휴이거나 측정 대상이 바뀌면 화면의 사유를 확인하고 새 기준 구간이 준비된 뒤 다시 변경하세요. Custom에서는 좌·우로 비율을 조정하고 **Apply**를 선택합니다.
5. **Stop**에서 Chrome 인스턴스를 선택하고 **Stop Instance**를 확정합니다. Chrome이 종료되고 Codex는 계속 실행됩니다. Chrome을 다시 실행한 뒤 브라우저 창을 닫아도 ARG가 종료를 감지합니다.
6. Chrome을 다시 실행하고 **Exit**를 엽니다. 메뉴에는 **Cancel**과 **Stop All and Exit**가 있습니다. 관리 프로그램이 있으면 기본 선택은 **Cancel**입니다. 이때 **Enter**를 누르거나 **Esc**로 돌아가면 두 프로그램이 계속 실행됩니다. 둘 다 닫고 셸로 돌아가려면 **Stop All and Exit**를 직접 선택하세요. 관리 프로그램이 0개면 이 항목이 기본 선택입니다.

전체 종료 뒤 셸의 종료 코드는 0이었고 외부 시험 프로세스와 파일은 유지됐습니다. [UTM 관측 기록과 검증 범위](https://github.com/sys-arg/arg-ubuntu/blob/0fb2e6309560d6a62d232ee423c8a78b8ff2ee23/docs/acceptance-tests.md#2026-12-19-utm-제출-후보-실제-인수)

## 실행이 막힐 때

| 표시 또는 증상 | 확인할 내용 |
| --- | --- |
| `Not installed` | Codex CLI 또는 Google Chrome을 선택하면 `Manual Setup Required`에서 공식 설치 링크를 확인할 수 있습니다. 설치 후 Ubuntu 데스크톱의 터미널에서 ARG를 다시 실행합니다. |
| `Installed / Not ready` 또는 `GUI unavailable` | 설치 파일은 발견됐습니다. tty나 GUI 연결 없는 SSH에서 실행했다면 Ubuntu 데스크톱의 터미널에서 다시 실행합니다. 상세 메시지에 따라 xterm, `xdpyinfo` 또는 `wayland-info`와 연결 상태를 확인합니다. |
| `Installation unknown / Not ready` | 설치 여부를 확인할 수 없습니다. 상세 진단의 경로와 접근 권한을 확인한 뒤 다시 탐색합니다. Stop 화면의 `Unknown`은 관리 프로그램의 현재 상태를 확정할 수 없다는 뜻입니다. |
| User Manager·D-Bus 초기화 실패 | 일반 사용자 로그인 세션에서 `systemctl --user show -p Version`으로 연결을 확인합니다. `stat -fc %T /sys/fs/cgroup`의 cgroup v2 출력은 `cgroup2fs`입니다. |
| Controller lock 보유 메시지 | 같은 사용자 계정에서 먼저 실행한 ARG를 사용하거나 그 창에서 정상 종료한 뒤 다시 실행합니다. |
| `Request: Busy` | 이번 입력은 접수되지 않았습니다. `Last accepted`는 이전에 접수된 작업의 상태입니다. 잠시 기다린 뒤 원하는 동작을 다시 선택하세요. |

## 프로젝트 구조

**Weight**에서 정책을 고르면 Controller가 사용자 systemd를 통해 Agent와 App 그룹의 가중치를 적용합니다. **Monitor**는 각 관리 scope의 커널 통계를 읽습니다. 아래 그림의 화살표는 요청과 측정값이 이동하는 방향입니다.

```mermaid
flowchart LR
    UI["터미널 화면 · ncursesw"] -->|사용자 요청| C["Controller"]
    C -->|실행 및 가중치 설정| S["systemd User Manager"]
    S -->|그룹과 실행 단위 관리| G["cgroup v2 · slice와 scope"]
    G -->|CPU 시간 및 메모리| M["Monitor"]
    M -->|그룹별 집계| C
    C -->|상태 갱신| UI
```

| 경로 | 역할 |
| --- | --- |
| [Makefile](Makefile) | `src/*.c`를 컴파일하고 루트에 `arg`를 생성합니다. |
| [src/](src/) | 프로그램 진입점, TUI, Controller, 실행·종료·자원 관리 구현입니다. |
| [include/](include/) | 모듈이 공유하는 타입과 공개 인터페이스입니다. |
| [docs/](docs/) | CPU 정책과 프로세스 생명주기 설계, UTM 인수 및 성능 검증 기록입니다. |

### 기술 스택

| 영역 | 기술 | ARG에서의 역할 |
| --- | --- | --- |
| 언어와 빌드 | C11, GCC, GNU Make, pkg-config | Ubuntu용 실행 파일을 빌드합니다. |
| 화면과 동시 처리 | ncursesw, POSIX threads | 메인 스레드는 키 입력과 화면 갱신을 맡고 작업 스레드는 백엔드 요청을 처리합니다. |
| 프로세스 관리 | POSIX/Linux API, Unix 도메인 소켓, pidfd | 자식 실행을 승인하고 관리 대상의 종료를 추적합니다. |
| 자원 제어와 측정 | libsystemd의 sd-bus, systemd-run, cgroup v2 | 실행별 scope를 만들고 그룹의 CPU 가중치를 적용하며 CPU·메모리 통계를 읽습니다. |

## 코드 규모와 시스템 프로그래밍 구현

**제품 C 코드 11,869줄**입니다. 제출용 `main`의 저장소 루트에서 `cloc --include-lang=C .`로 재현할 수 있습니다. 개발 브랜치에서는 `cloc --include-lang=C src`로 제품 소스만 집계합니다. cloc 1.98 기준 C 파일 27개의 `code` 합계이며 빈 줄 776개와 주석 196줄은 별도 집계됩니다.

### 주요 시스템 콜

제품 C 소스에서 용도를 확인한 주요 호출은 아래 **18종**입니다. 제품 C 코드에서 사용하는 POSIX/Linux 인터페이스 이름을 기준으로 중복을 제거했습니다. `pidfd_open`과 `close_range`는 `syscall(SYS_…)`로 호출합니다.

| 용도 | 호출 | 제품에서 하는 일 |
| --- | --- | --- |
| 프로세스 생명주기 | `fork`, `setsid`, `execve`, `waitpid` | 자식을 생성해 세션을 분리하고 실행 파일을 시작합니다. 부모는 직접 생성한 자식의 종료 상태를 회수합니다. [프로세스 관리](src/process_manager.c) |
| 실행 전 통신과 I/O | `socketpair`, `pipe2`, `read`, `write`, `dup2` | 부모의 실행 허가를 자식에게 전달하고, 자식의 실행 준비 오류를 파이프로 보고하며 표준 입출력을 재지정합니다. [실행 준비](src/process_manager.c) |
| 프로세스 추적과 FD 정리 | `pidfd_open`, `poll`, `close_range` | PID에 대응하는 파일 디스크립터로 종료를 감지하고, 자식이 상속한 불필요한 디스크립터를 실행 전에 닫습니다. [프로세스 추적](src/process_manager.c) |
| 상태 저장과 중복 실행 방지 | `openat`, `fstatat`, `fsync`, `renameat`, `unlinkat`, `flock` | 디렉터리를 기준으로 상태 파일을 열고 검사합니다. 임시 파일을 동기화한 뒤 원자적으로 교체하고, 실패하면 임시 파일을 정리합니다. 잠금은 같은 사용자 계정에서 Controller가 중복 실행되는 것을 막습니다. [상태 파일 I/O](src/state_io.c) |

### 고급 시스템 기법

- **스레드와 동기화** — ncursesw 메인 스레드가 입력과 화면 갱신을 맡고, POSIX 작업 스레드가 백엔드 요청을 처리합니다. 뮤텍스로 공유 상태를 보호하고 조건변수로 작업 스레드를 깨웁니다. [Controller](src/controller.c) · [TUI](src/tui.c) · [Controller 통합 기록](docs/PR54.md)
- **Unix 도메인 소켓 IPC와 프로세스 식별** — 부모는 자식의 UID와 시작 시각을 확인하고 pidfd를 확보한 뒤 소켓으로 실행 허가를 보냅니다. 자식은 허가를 받은 뒤 `execve`를 호출합니다. [프로세스 실행](src/process_manager.c)
- **systemd 사용자 D-Bus와 cgroup v2** — systemd 사용자 D-Bus로 두 그룹의 slice에 CPUWeight를 설정합니다. 각 프로그램은 해당 그룹 아래의 scope에서 실행되며, ARG는 커널의 `cpu.weight`를 다시 읽어 실제 적용값을 확인합니다. Monitor는 scope의 `cpu.stat`과 `memory.current`를 읽습니다. CPU Usage 100%는 논리 CPU 하나에 해당하며, Observed CPU Share는 관측 구간에 두 그룹이 실제 사용한 CPU 시간의 비율입니다. [cgroup 관리](src/cgroup_manager.c) · [측정값 수집](src/metrics.c) · [CPUWeight 정책](docs/cpu-policy.md)

## 성능 평가

**이번 CPU 경합 실험에서 App 우선 정책은 Chrome의 응답성과 Codex의 처리량을 동시에 유지하지 못했습니다.** Balanced에서 App 우선으로 바꾸자 Chrome의 평균 클릭 지연은 3.35 ms에서 2.90 ms로 줄었지만, 느린 클릭을 나타내는 95백분위 지연(P95)은 10.40 ms에서 12.97 ms로 늘었습니다. 같은 30초 동안 Codex가 완료한 GCC 컴파일은 시행 평균 81.67개에서 27.00개로 약 67% 줄었습니다.

UTM Ubuntu ARM64에서 제품 커밋 `e70dde4`로 측정했습니다. 논리 CPU 두 개에서 Codex의 로컬 GCC 작업과 Chrome의 Web Worker에 부하를 주고, 5초 예열 후 시행당 30초 동안 클릭 37건을 수집했습니다. Chrome 지연은 클릭 핸들러 진입부터 다음 프레임 콜백까지입니다. 표는 유효 시행의 평균이며 P95 열은 시행별 P95의 평균입니다. [측정 절차 및 지표](https://github.com/sys-arg/arg-ubuntu/blob/fe18f26106d1f67d64845056b161c7da7a4db68b/docs/benchmark.md#phase-b-실제-제품-수집기)

| 정책 (Agent/App 가중치) | 유효 시행 | App CPU 비중 | Chrome 평균 / P95 | GCC 완료 / 30초 |
| --- | ---: | ---: | ---: | ---: |
| Balanced (100/100) | 3 | 50.74% | 3.35 / 10.40 ms | 81.67 |
| App 우선 (100/400) | 3 | 79.72% | 2.90 / 12.97 ms | 27.00 |
| Agent 우선 (400/100) | 2 | 23.93% | 8.37 / 19.85 ms | 141.50 |

App 우선에서는 Balanced보다 App CPU 비중이 28.98%p 높아졌습니다. 150 ms 지연 주입 대조는 재시행에서 클릭 37/37건, 평균 155.09 ms, P95 159.70 ms였습니다. ARG 미적용 기준선은 자동 정리 검증에 실패해 정책 비교에서 제외했습니다. Agent 우선 추가 시행, 제품 유휴 측정과 독립 검토는 남아 있습니다. [성능 평가 이슈](https://github.com/sys-arg/arg-ubuntu/issues/24)

커널의 CPUWeight 동작을 먼저 확인한 Phase A의 그래프 8종도 볼 수 있습니다. 위 표는 실제 ARG에서 Codex와 Chrome을 실행한 Phase B 결과입니다. [Phase A 그래프 모음](https://github.com/sys-arg/arg-ubuntu/issues/24#issuecomment-7438422085)

## 빌드·실행 검증

Ubuntu 24.04 ARM64의 새 환경에서 빌드 의존성을 설치하고 Codex CLI 0.179.0과 Google Chrome 159.0.8154.112의 설치 및 버전 출력을 확인했습니다. UTM X11에서는 기존 설치본으로 Codex 로그인 화면과 Chrome 창을 열고, 네 가지 CPU 정책, 두 그룹의 Monitor 집계, Chrome 선택 종료·재실행·자연 종료를 확인했습니다. 두 창이 열린 상태에서 전체 종료 후 셸의 종료 코드는 0이었고 터미널 속성과 Controller 잠금이 복구됐습니다. GUI 환경 변수를 제거한 실행에서는 두 프로그램의 설치 경로와 데스크톱 터미널 안내가 표시됐습니다. Codex 계정 인증과 온라인 응답은 검수 범위 밖입니다.

가중치 비교와 종료 메뉴는 UTM에서 Codex 로그인 화면과 Chrome 페이지를 열어 확인했습니다. 각 프로그램의 `/proc/<PID>/cgroup`이 systemd가 보고한 관리 scope와 일치했습니다. 종료 메뉴에서 **Cancel**을 누른 뒤 두 프로그램이 유지됐고, **Stop All and Exit**를 선택한 뒤에는 관리 scope가 0개였으며 터미널 설정이 복원됐습니다.

| All Groups에 표시된 구간 | Agent/App 가중치 | Agent CPU 시간 비율 | App CPU 시간 비율 |
| --- | ---: | ---: | ---: |
| Before · 10.3초 | 100/100 | 2.9% | 97.1% |
| After · 10.4초 | 100/400 | 25.4% | 74.6% |

위 수치는 별도 부하를 주지 않은 한 세션의 화면 관측값입니다. CPU 경합에서 Chrome 클릭 지연과 Codex 작업량을 측정한 결과는 [성능 평가](#성능-평가)에 있습니다.

개발 커밋 `1b13d12`에서 클린 빌드, Help, C 테스트 실행 파일 17종과 PTY 테스트 30건이 통과했습니다. [개발 테스트](https://github.com/sys-arg/arg-ubuntu/tree/1b13d1247f9725daa509944c07d8e2193c3c3a02/tests)

<details>
<summary>개발 테스트 재현 명령</summary>

Python 3는 개발용 PTY 테스트에서 사용합니다.

```bash
git clone -b dev https://github.com/sys-arg/arg-ubuntu.git arg-ubuntu-dev
cd arg-ubuntu-dev
git switch --detach 1b13d1247f9725daa509944c07d8e2193c3c3a02
sudo apt install python3
make clean && make
./arg --help
make -f tests/Makefile test
```

</details>

## 알려진 한계

- GUI 없이 ARG에서 Agent를 실행하는 기능, 자동 설치, **Keep Programs**와 재실행 복구, Claude Code·VS Code 실행은 후속 범위입니다. [MVP 범위](https://github.com/sys-arg/arg-ubuntu/issues/46)
- Chrome이 종료 요청 뒤 제한 시간 안에 닫히지 않아 `Exit partially complete`가 한 차례 관측됐습니다. Stop 화면에서 인스턴스 상태를 확인하고 종료 화면에서 다시 시도할 수 있습니다. 후속 UTM 반복 시험 세 번은 첫 요청에 종료됐습니다. 과거 ARM64 Registry 단언 실패의 원인과 Monitor·커널의 정밀 동시 샘플 비교는 미확정입니다. [종료 검증 및 남은 범위](https://github.com/sys-arg/arg-ubuntu/issues/57)

## 팀원

| [<img src="https://avatars.githubusercontent.com/u/279979395?s=160" width="88" alt=""><br>**김태욱**](https://github.com/peter101802) | [<img src="https://avatars.githubusercontent.com/u/131629563?s=160" width="88" alt=""><br>**홍봉기**](https://github.com/bbong8) | [<img src="https://avatars.githubusercontent.com/u/249083149?s=160" width="88" alt=""><br>**남준우**](https://github.com/NamJoonwoo) |
| :---: | :---: | :---: |
| [@peter101802](https://github.com/peter101802) | [@bbong8](https://github.com/bbong8) | [@NamJoonwoo](https://github.com/NamJoonwoo) |
| 학번 2023017869 | 학번 2023017368 | 학번 2025005458 |
| 설치 탐색 · 상태 저장<br>성능 평가 | cgroup · CPUWeight<br>프로그램 실행·생명주기 · 제출 통합 | TUI · Monitor · Controller 통합<br>제품 인수 |

[라이선스](LICENSE)
