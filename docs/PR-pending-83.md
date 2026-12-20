# 연구 질문과 제품 실측 결론 및 팀원 소개

## 관련 Issue

[Issue #83](https://github.com/sys-arg/arg-ubuntu/issues/83) · [성능 평가 #24](https://github.com/sys-arg/arg-ubuntu/issues/24)

## 구현한 기능

[프로젝트 개요](../README.md#프로젝트-개요)에 계층형 cgroup으로 앱 응답성과 에이전트 처리량을 함께 유지할 수 있는지 묻는 연구 질문을 넣었다. [성능 평가](../README.md#성능-평가) 첫 문단에서 UTM 제품 실험의 Chrome 클릭 지연과 Codex의 GCC 완료 수로 답했다.

## 주요 변경 사항

- Balanced와 App 우선의 Chrome 평균 및 P95 지연을 구분하고, 시행당 30초에 완료한 GCC 작업 수를 비교했다. 표에는 유효 시행 수와 기존 측정값을 유지했다.
- [팀원 표](../README.md#팀원)는 프로필 사진과 계정 링크를 세 열로 배치하고 같은 열에 이름, 학번과 담당 역할을 표시한다.

## 검증 결과

기존 제품 표와 첫 문단의 원 수치 여섯 개를 대조했다. 81.67개에서 27.00개로 감소한 비율은 반올림해 67%다. 팀원별 정보를 요청 내용과 대조하고 GitHub 계정과 프로필 사진 세 개의 공개 응답을 확인했다.

Ubuntu 24.04 ARM64의 새 개발 소스 디렉터리에서 아래 명령을 실행했다. 클린 빌드와 도움말, C 테스트 실행 파일 17종과 PTY 테스트 30건이 통과했다.

```bash
make clean && make
./arg --help
make -f tests/Makefile test
```

제품 코드와 측정 방법은 동일해 GUI 및 성능 실험은 기존 기록을 사용했다.
