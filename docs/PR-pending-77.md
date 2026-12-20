# 제출용 README 개편 반영

## 관련 Issue

[Issue #77](https://github.com/sys-arg/arg-ubuntu/issues/77) · [개발 PR #78](https://github.com/sys-arg/arg-ubuntu/pull/78)

## 구현한 기능

[제출 README](../README.md)는 UTM 화면에서 옮긴 가중치 적용 결과를 첫머리에 보여 준다. 시연 순서와 각 화면의 기대 결과, Controller와 cgroup v2의 연결, 소스·설계 문서 위치를 설명한다. 구현 근거와 개발 테스트 결과는 [PR #78 기록](PR78.md)에 있다.

## 주요 변경 사항

개발 커밋 `22daceb72cd4f5cfbcbc9cb8dae3a472554c5bab`의 README와 변경 기록을 제출본에 반영했다. C 코드 11,681줄, 기능 6개, 주요 호출 18종과 기존 제품 성능 실측표를 대조했다.

## 검증 결과

제출 후보 아카이브를 Ubuntu 24.04 ARM64 새 디렉터리에 풀어 일반 사용자로 아래 명령을 실행했다. 의존성 검사와 빌드가 통과했고 도움말은 `Usage: arg [--help]`였다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean && make
./arg --help
```

제출 트리에서 목차, 파일과 디렉터리 링크, 화면 발췌, 구조도의 연결을 확인했다. 제품 소스와 Makefile은 v1.0.0과 동일하다. GUI 시연과 성능 결과의 근거는 README에서 연결하는 기존 UTM 검수 및 측정 기록이다.
