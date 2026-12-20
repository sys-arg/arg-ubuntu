# 첫 실행과 시연 중심의 README

## 관련 Issue

[Issue #77](https://github.com/sys-arg/arg-ubuntu/issues/77) · [기능과 구현 근거 #74](https://github.com/sys-arg/arg-ubuntu/issues/74)

## 구현한 기능

[README](../README.md)에 UTM 화면에서 옮긴 출력, 사용자 메뉴별 확인 방법, 빌드와 실행 순서, 기술 스택과 구조도를 배치했다. 구조도는 [프로그램 진입점](../src/main.c)의 `main()`에서 연결하는 Controller와 TUI, [Monitor](../src/monitor.c)의 `arg_monitor_sample()`에서 읽는 cgroup v2 통계를 따른다. [참고 프로젝트](https://github.com/SysProgCompArch/multiplay-chess#readme)의 문서 구성을 참고했다.

## 주요 변경 사항

첫 화면에서 기능과 코드 규모를 확인하고 빌드·시연·구현·측정 항목으로 이동할 수 있다. 가중치와 실제 점유율의 의미, 빌드와 GUI 시연의 전제 조건을 구분했다. Phase A 커널 실험 그래프의 출처는 Phase B 제품 실측표 아래에 명시했다.

## 검증 결과

Ubuntu 24.04 ARM64의 새 소스 디렉터리에서 일반 사용자로 아래 명령을 실행했다. 빌드와 도움말, C 테스트 실행 파일 17종과 PTY 테스트 30건이 통과했다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean && make
./arg --help
make -f tests/Makefile test
```

기능 표 6행, 주요 호출 18종, 성능 수치와 UTM 출력 발췌를 이전 README와 대조했다. 내부 목차, 파일·디렉터리 링크와 다이어그램의 노드·연결을 검사했다. GitHub Markdown API에서 Mermaid 블록과 접이식 테스트 안내가 처리되는지 확인했다. 문서 개편이므로 UTM GUI와 성능은 기존 관측 기록을 사용했다.
