# 발표용 MVP 최종 실제 인수 결과 기록

## 관련 Issue

- 기능 인수 검증은 C 담당이며 필수 선행 #19의 Closed·Completed를 확인했다. #22의 실제 통합 기준은 `dev`에 병합된 PR #54다. [Issue #23](https://github.com/sys-arg/arg-ubuntu/issues/23) · [Issue #19](https://github.com/sys-arg/arg-ubuntu/issues/19) · [Issue #22](https://github.com/sys-arg/arg-ubuntu/issues/22) · [PR #54](https://github.com/sys-arg/arg-ubuntu/pull/54)
- 발표용 MVP와 검증 수준은 #45·#46을 따른다. 실제 제품 성능 측정은 B 담당 #24 범위다. [Issue #45](https://github.com/sys-arg/arg-ubuntu/issues/45) · [Issue #46](https://github.com/sys-arg/arg-ubuntu/issues/46) · [Issue #24](https://github.com/sys-arg/arg-ubuntu/issues/24)

## 구현한 기능

- 기존 BUILD~DEMO 재현 절차와 PR #49 사전 준비 기록을 보존했다. 사용자 제공 터미널 관측과 PR #54의 실측 요약·작성자 자동 회귀를 대조해 실제 사례, 미검증 조건, 재현된 결함과 후속 범위를 문서화했다. [최종 MVP 실제 인수 판정](acceptance-tests.md#최종-mvp-실제-인수-판정) · [PR #49 준비 기록](PR49.md)
- 초기 통합, 데모 UI 이식, 리뷰 수정, 최종 스모크 및 `dev` 병합의 SHA를 기록했다. Git diff와 트리 SHA로 최종 검증 후보 `7a48daf4a13faddaf0768221a540aa69ce7c64a6`과 병합 `1667fcc060f4b2cc597f73b61de9fe5fa3bce910`의 파일 동일성을 확인했다. 실제 실행 증거에는 검증 당시 후보 SHA를 사용했다. [검증 환경과 기준 커밋](acceptance-tests.md#최종-mvp-검증-환경과-기준-커밋)

## 주요 변경 사항

- [인수 테스트 문서](acceptance-tests.md)에 실측 환경, 항목별 판정, 커널 원시값, 종료 증거, 독립 리뷰 결과와 잔여 항목을 추가했다.
- 이 문서에 #23의 변경 범위와 2차 검증을 기록했다. 변경 범위는 Markdown 두 파일이다. [#22 통합 변경 기록](PR-pending-22.md)의 `PR54.md` 이름 정리는 #22 후속으로 남긴다.

## 검증 결과

- 기존 실제 인수는 Ubuntu 24.04.4 LTS, WSL2/WSLg, Linux `6.18.58.1-microsoft-standard-WSL2`, x86_64, 일반 사용자 UID 1000, systemd 255.4와 cgroup v2에서 수행했다. 기존 빈 transient slice 세 개를 수동 확인 후 재사용했다. 이때 환경 점검의 종료 코드는 `1`이다. [환경과 기준 커밋](acceptance-tests.md#최종-mvp-검증-환경과-기준-커밋)
- 기존 최종 후보의 작성자 보고는 기본·C11 `-Wall -Wextra -Werror` 빌드, C 17/17, Python PTY 28/28과 결함 재현 회귀 4/4가 통과했다고 기록한다. Lifecycle 프로필 정리 테스트의 첫 실행은 타임아웃됐고 단독·전체 재실행은 통과했다. [PR #54 보고](https://github.com/sys-arg/arg-ubuntu/pull/54)
- 실제 제품에서 Codex·Chrome 창과 scope, 실행 중 Weight·Monitor, 자연 종료·선택 Stop·Stop All, 중복 실행 차단과 D-Bus 초기화 오류를 관측했다. 최종 후보는 `ARG_EXIT=0`이었고 개별 scope와 ARG 프로세스가 없었으며 기존 세 slice는 모두 `populated=0`이었다. [항목별 판정](acceptance-tests.md#최종-mvp-실제-인수-판정) · [최종 종료 증거](acceptance-tests.md#최종-후보-종료-증거)
- 이번 문서 작업은 지정 작업 브랜치에서 GitHub로 #23 본문을 착수와 2차 검증 때 조회해 일치 여부를 확인했다. `origin/dev`가 지정 기준 SHA임을 확인하고, 상대 경로·앵커와 GitHub 증거 링크, 기존 절차 및 준비 결과의 보존, 수치·시간·커밋·변경 경로를 대조했다. 제품 GUI와 systemd/cgroup 인수, 빌드·회귀와 성능 실측은 이번 문서 작업에서 재실행하지 않았다.

저장소 루트에서 기준 커밋과 최종 후보의 diff 및 이 문서 변경을 확인한 명령이다.

```bash
git diff --exit-code 7a48daf4a13faddaf0768221a540aa69ce7c64a6 1667fcc060f4b2cc597f73b61de9fe5fa3bce910 --
git diff --check
git diff --cached --check
git diff --cached --name-status origin/dev
```

## 남은 인수와 제품 전달

- Registry 기본 실패·최신성, 실제 Run 실패와 프로필 격리, PID/start time 완전 대조, Pending 중 동작과 일부 실패 조건, 종료 회수·프로필 정리·외부 대상 보호, 순서와 시각이 기록된 단일 세션 DEMO의 증거가 남았다. 발표 App이 이탈할 경우 동일 인스턴스의 재편입 및 실제 소속도 확인해야 한다. [Issue #23 완료 조건](acceptance-tests.md#issue-23-완료-조건과-24-전달)
- PR #53에서 재현한 Stop 만료 후 `Stopping` 잔존과 Stop All의 이전 실패 혼입은 미해결이다. 최종 후보를 별도로 독립 재리뷰하지 않았다. [잔여 결함 기록](acceptance-tests.md#리뷰와-알려진-결함) · [PR #53 독립 재리뷰](https://github.com/sys-arg/arg-ubuntu/pull/53#pullrequestreview-6211337433)
- 문서화 변경은 제출 준비가 됐다. #23의 전체 실제 인수는 남아 있으며 #24에는 `1667fcc060f4b2cc597f73b61de9fe5fa3bce910`을 측정용 기반으로 전달할 수 있다. [Issue #23](https://github.com/sys-arg/arg-ubuntu/issues/23) · [Issue #24](https://github.com/sys-arg/arg-ubuntu/issues/24)
