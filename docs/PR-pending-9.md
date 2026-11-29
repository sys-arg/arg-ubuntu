# Issue #9 C11 빌드 기반 및 공용 인터페이스 검토 초안

## 관련 Issue

- [Issue #9](https://github.com/sys-arg/arg-ubuntu/issues/9)
- [Issue #28](https://github.com/sys-arg/arg-ubuntu/issues/28)

## 구현한 기능

### 제품 빌드와 진입점

- 동작 — 저장소 루트에 `arg`를 빌드한다. `--help`는 초기화 없이 stdout에 사용법을 출력하고 성공한다. 인자 없는 실행과 알 수 없는 인자는 stderr에 사유를 출력하고 실패한다.
- 사용 기술 — GCC C11, GNU Make, pkg-config의 6개 라이브러리 플래그, 컴파일과 링크의 `-pthread`.
- 핵심 코드 — [Makefile](../Makefile)의 `arg`와 `clean` 타깃, [src/main.c](../src/main.c)의 `main()`.

### 공용 인터페이스 초안

- 동작 — 그룹·프로그램·인스턴스 식별자, 설치 상태와 이벤트, 가중치 초안·요청·커널 관측값을 정의한다. Monitor는 읽기 전용 scope 스냅샷을 받고 PID 미확인 상태에서도 소유·점유가 확인된 scope를 측정할 수 있다. 사용자 명령은 요청 수락과 실행 완료를 구분한다.
- 사용 기술 — C11 구조체·열거형, 읽기 전용 입력의 `const`, 명령 전달 함수 포인터. 설치 이벤트는 값으로 넘겨 메인 스레드에서 소비하고, Activity Log 호출은 메인 스레드로 제한한다. 직접 자식은 PID별 단일 소유 모듈이 `waitpid()`로 회수한다는 계약을 제안한다.
- 핵심 코드 — [arg_types.h](../include/arg_types.h)의 공용 타입, [monitor.h](../include/monitor.h)의 `arg_monitor_sample()`, [tui.h](../include/tui.h)의 `ArgCommandHandler`, [logger.h](../include/logger.h)의 `arg_log_append()`와 `arg_log_read()`.

### 개발 테스트

- 동작 — `tests/test_*.c`와 `tests/test_pty_*.py`를 자동 등록하고, 빌드나 테스트 실패를 실행 상태에 반영한다.
- 사용 기술 — GNU Make, C assert, Python 3의 PTY와 터미널 속성 검사.
- 핵심 코드 — [tests/Makefile](../tests/Makefile)의 `test` 타깃, [test_headers.c](../tests/test_headers.c)의 `main()`, [test_pty_cli.py](../tests/test_pty_cli.py)의 `CliTest`.

## 주요 변경 사항

- [.gitignore](../.gitignore)에 제품 및 개발 테스트 산출물 경로를 추가했다.
- 공개 헤더를 공용 타입과 C 담당 모듈의 검토용 선언으로 추가했다. 실제 기능은 해당 후속 이슈에서 구현한다.
- 개발 테스트 전체를 `tests/`에 두어 #28 제출 경로 규칙을 적용한다.

## 검증 결과

- Ubuntu 24.04.4 LTS 일반 사용자에서 GCC 13.3.0, GNU Make 4.3, Python 3.12.3으로 검증했다. 기준 `dev` 커밋은 `56a01a64c8752241e0e343c52bde41c7fad00f9f`다.
- 저장소 루트에서 아래 명령이 통과했다. C 단위 테스트 1개와 PTY 테스트 4개가 성공했다.

  ```bash
  pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
  make -f tests/Makefile clean
  make clean && make && make -f tests/Makefile test
  ```

- 제품 파일만 복사한 임시 디렉터리에서 `make clean && make`, `test -x arg`, `timeout 5 ./arg --help`가 통과했다. 후속 `make clean`에서 실행 파일과 제품 객체 디렉터리가 제거됐다.
- 별도 임시 복사본에서 `make CC=false`와 `make -f tests/Makefile test-pty PYTHON=false`가 실패 상태를 반환하는 것을 확인했다.
- GitHub에서 #9 본문을 다시 조회해 완료 조건을 기준 브랜치와 작업 트리의 변경에 대조했다.
- A/B/C 검토와 공용 계약 확정이 남아 있다. 헤더 테스트는 선언과 검토용 데이터의 컴파일을 확인한다. 실제 ncurses 화면, systemd User Manager, cgroup v2 및 GUI 연동은 후속 기능에서 검증한다.
