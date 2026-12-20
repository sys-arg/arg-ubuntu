# 제출 README의 기능과 시스템 프로그래밍 구현 근거

## 관련 Issue

[Issue #74](https://github.com/sys-arg/arg-ubuntu/issues/74) · [제출본 검증 #64](https://github.com/sys-arg/arg-ubuntu/issues/64)

## 구현한 기능

[README](../README.md)에서 기능마다 메뉴, 사용자의 동작과 관찰 결과를 연결했다. 설치 진단은 실행 전에 확인할 수 있다. 선택 종료는 한 인스턴스를 대상으로 하고, 전체 종료는 모든 관리 인스턴스 정리와 터미널 복원까지 확인한다. 설치 진단의 표시는 [screens_run_view()](../src/screens_run.c), 두 종료 요청의 처리는 [screens_stop_action()](../src/screens_stop.c)과 [screens_exit_action()](../src/screens_exit.c)에서 확인했다.

## 주요 변경 사항

- 제품 소스의 규모를 제출 태그, cloc 버전, 명령, 파일 수와 함께 기록했다.
- 부모·자식 간 통신과 프로세스 식별은 [pm_spawn()](../src/process_manager.c), Controller 중복 방지는 [arg_state_lock()](../src/state_io.c) 등 대표 호출을 실제 용도별로 묶었다.
- POSIX 스레드 동기화, Unix 도메인 소켓 IPC, D-Bus와 cgroup v2의 역할을 실행·측정 흐름에 연결했다.

## 검증 결과

Ubuntu 24.04 ARM64에서 제출 태그 v1.0.0의 아카이브 루트를 측정했다. cloc 1.98 기준 C 파일 27개, 빈 줄 766개, 주석 194줄, 코드 11,681줄이었다.

```bash
cloc --include-lang=C .
```

Ubuntu 컨테이너의 일반 사용자로 개발 소스를 별도 디렉터리에 풀어 아래 명령을 실행했다. 빌드, Help, C 테스트 실행 파일 17종, PTY 테스트 30건이 통과했다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean && make
./arg --help
make -f tests/Makefile test
```

기능 표 6행의 메뉴와 동작을 소스 및 [UTM 인수 기록](acceptance-tests.md)과 대조했다. README의 대표 호출 이름 18개가 각 링크의 C 코드에서 사용되는지, 로컬 링크 15개가 파일을 가리키는지, `git diff --check origin/dev`가 통과하는지 확인했다. 제품 코드가 동일해 GUI 시연과 성능 실험은 기존 결과를 사용했다.
