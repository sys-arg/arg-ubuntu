# 제출본 연구 질문·결론 및 팀원 소개 반영

## 관련 Issue

[Issue #83](https://github.com/sys-arg/arg-ubuntu/issues/83) · [개발 PR #84](https://github.com/sys-arg/arg-ubuntu/pull/84)

## 구현한 기능

[제출 README](../README.md)는 프로젝트 개요의 연구 질문에 [성능 평가 첫 문단](../README.md#성능-평가)에서 답한다. [팀원 소개](../README.md#팀원)는 세 명의 GitHub 프로필과 역할을 각각 한 열에 표시한다.

## 주요 변경 사항

개발 커밋 `b975ed0c550e25649dc120593446fb6580cd209a`에서 README와 [개발 검증 기록](PR84.md)을 반영했다. 같은 UTM 실험의 Chrome 평균, P95와 Codex의 로컬 컴파일 처리량을 비교했다. 기존 성능 표와 미적용 기준선 제외 사유를 유지했다.

## 검증 결과

요청한 팀원 순서와 표의 계정·이미지·이름·학번 연결을 GitHub가 렌더링한 HTML과 대조했다. 제출 후보는 v1.0.0과 제품 코드와 빌드 정의가 동일하다. Ubuntu 24.04 ARM64에서 후보 아카이브를 별도 디렉터리에 풀고 일반 사용자로 클린 빌드와 Help를 확인했다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean && make
./arg --help
```

이번 변경은 기존 실험 결과의 해석과 README 편집으로, 추가 UTM 성능 측정은 수행하지 않았다.
