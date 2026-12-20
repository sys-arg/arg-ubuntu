# 제출 브랜치 README 갱신

## 관련 Issue

[Issue #74](https://github.com/sys-arg/arg-ubuntu/issues/74) · [개발 PR #75](https://github.com/sys-arg/arg-ubuntu/pull/75)

## 구현한 기능

제출용 [README](../README.md)에 여섯 사용자 기능의 메뉴와 완료 결과를 적었다. 예를 들어 [screens_monitor_view()](../src/screens_monitor.c)는 그룹별 실행 수와 측정 scope 수를 구분하고, [arg_resource_apply()](../src/resource_controller.c)는 선택한 CPU 정책을 저장하고 적용을 요청한다. 대표 시스템 콜 18종과 세 가지 고급 시스템 기법의 역할은 제품 C 소스에 연결했다.

## 주요 변경 사항

개발 커밋 `5da11556c493fa7f31aa29cbf845185669694d6c`의 README 변경분과 [개발 검증 기록](PR75.md)을 제출 브랜치에 반영했다. 기존 제출 버전 표기를 유지했다.

## 검증 결과

Ubuntu 24.04 ARM64의 새 디렉터리에 제출 후보를 풀고 일반 사용자로 아래 명령을 실행했다.

```bash
cloc --include-lang=C .
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean && make
./arg --help
```

- cloc 1.98의 결과는 C 파일 27개, 빈 줄 766개, 주석 194줄, 코드 11,681줄이었다. 클린 빌드와 Help가 통과했다.
- `git diff --exit-code v1.0.0 -- src include Makefile`로 제품 코드와 빌드 정의의 동일성을 확인했다. 제출 후보의 기능 표 6행, 대표 호출 18종의 실제 코드 위치, 고급 기법 3항목, README의 로컬 링크 15곳을 점검했다.
- 빌드 컨테이너는 로그인 세션의 런타임 디렉터리가 없어 Controller 잠금 단계에서 종료됐다. 사용자 런타임 디렉터리를 제공한 일회용 컨테이너에서는 초기 메뉴가 표시됐고, systemd User Manager가 없어 cgroup 초기화 단계에서 종료됐다. 전체 GUI 시연과 정상 종료의 근거는 같은 제품 소스로 수행한 [기존 UTM 검수](https://github.com/sys-arg/arg-ubuntu/pull/73)다.
