# 제출본 실행 화면 미리보기 갱신

## 관련 Issue

[Issue #80](https://github.com/sys-arg/arg-ubuntu/issues/80) · [개발 PR #81](https://github.com/sys-arg/arg-ubuntu/pull/81)

## 구현한 기능

[제출 README](../README.md#실행-화면-미리보기)에 UTM에서 실행한 실제 모니터 화면을 표시한다. 화면은 Codex와 Chrome을 실행한 상태의 그룹별 자원 사용량, 가중치와 모니터링 대상 수를 보여 준다.

## 주요 변경 사항

개발 커밋 `988a0da0d457d0e8ae2b0e13dfae6e5ad8bb5811`의 README와 [실행 기록](PR81.md)을 반영했다. PNG는 개발 이력의 고정 커밋에서 불러온다.

## 검증 결과

제출 후보에서 PNG 주소와 한국어 대체 텍스트를 GitHub Markdown 렌더링 결과와 대조했다. 익명으로 받은 이미지의 크기와 바이트가 확인한 캡처와 일치했다. 제출 후보 아카이브의 제품 소스와 Makefile은 v1.0.0과 동일했고, Ubuntu 24.04 ARM64 일반 사용자로 아래 명령을 실행해 빌드와 Help를 확인했다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean && make
./arg --help
```

UTM에서 두 관리 프로그램이 열린 상태와 정상 종료 후 셸 복귀를 확인했다. 성능 실험은 이번 문서 변경 범위 밖이다.
