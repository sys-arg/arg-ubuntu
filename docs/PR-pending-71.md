# 제출 전 설치 안내와 Busy·종료 화면 개선

## 관련 Issue

[Issue #71](https://github.com/sys-arg/arg-ubuntu/issues/71)

## 구현한 기능

- [screens_view와 screen_request](../src/screens.c)는 이번 입력이 Busy로 거절되면 재시도를 안내하고 앞서 접수한 요청의 상태에 `Last accepted`를 표시한다. 요청 제출 횟수와 Controller 계약은 유지한다.
- [screens_open](../src/screens.c)은 Controller 스냅샷에서 종료 미확정 인스턴스 수를 읽는다. Exit 진입 시 하나라도 있으면 Cancel을, 0개이면 Stop All and Exit를 선택한다. 부분 종료 후 사용자가 이미 선택한 모드는 수동 재시도할 수 있다.

## 주요 변경 사항

- [TUI 입력](../src/tui.c)과 [종료 처리](../src/screens_exit.c)에 기본 선택을 연결했다. 개발 C 메뉴 및 Python PTY 테스트는 실제 Enter 입력과 접수된 요청을 확인한다.
- [README](../README.md)에 Codex 설치용 curl, 신규 설치 버전, 실제 GUI 시연, 8회 유효 경합 시행의 결과 및 미검증 항목을 반영했다.

## 검증 결과

- Ubuntu 24.04 ARM64 일반 사용자에서 개발 커밋 `7474f04`의 빌드 의존성 6개와 다음 명령을 확인했다. C 17종, PTY 30건(4+5+2+19)이 통과했다. Busy PTY는 이전 요청의 Pending·Succeeded, 다음 수동 재시도, 자동 중복 요청 부재를 확인한다.

```bash
make clean && make
./arg --help
make -f tests/Makefile test
```

- UTM Ubuntu X11에서 제품 변경 커밋 `3b5a59c`를 새로 복제·빌드했다. 빈 프로그램 목록에서 Exit의 기본 선택은 Stop All and Exit였다. Chrome 실제 창을 실행한 뒤 기본 선택은 Cancel이었다. Cancel 후 다시 진입해 Stop All and Exit를 선택했고 Chrome이 닫히고 셸 종료 코드 0을 확인했다. 두 커밋 간 제품 소스 차이는 없다.
- 성능 수치는 기존 제품 커밋 `e70dde4`의 예비 실측이다. 이번 UI 변경에서 성능 재측정과 Codex 온라인 인증은 수행하지 않았다.
