# README에 UTM 실행 화면 반영

## 관련 Issue

[Issue #80](https://github.com/sys-arg/arg-ubuntu/issues/80) · [README 구성 #77](https://github.com/sys-arg/arg-ubuntu/issues/77)

## 구현한 기능

[README 미리보기](../README.md#실행-화면-미리보기)에서 실제 그룹별 실행 수와 CPU·메모리 사용량을 볼 수 있다. 표는 [screens_monitor_view()](../src/screens_monitor.c)가 출력한다.

## 주요 변경 사항

- Ubuntu X11 일반 사용자 세션에서 제출본 ARG를 실행하고 Codex CLI와 Google Chrome을 하나씩 열었다. **Monitor → All Groups** 화면에서 ARG 터미널 본문만 잘라 1280×816 PNG로 저장했다.
- 화면에서는 Custom이 적용되고 두 그룹에 각각 `1 running / 1 monitored`가 표시됐다. 캡션은 설정 가중치 비율과 실제 CPU 점유 비율을 구분한다.
- 개발 브랜치가 이미지 원본을 관리한다. 양쪽 README는 같은 [고정 커밋의 PNG](https://raw.githubusercontent.com/sys-arg/arg-ubuntu/363ad2824904eb79169b65d29461372e472dee90/docs/images/arg-monitor.png)를 사용한다.

## 검증 결과

UTM에서 화면을 확인하고 **Exit → Stop All and Exit**로 시연을 마친 뒤 셸 복귀를 확인했다. 공개 이미지에 익명으로 접근해 원본과 바이트 단위로 비교했다. GitHub Markdown 렌더링 결과의 이미지 주소 및 대체 텍스트를 확인했다.

Ubuntu 24.04 ARM64에서 클린 빌드와 Help, C 테스트 실행 파일 17종, PTY 테스트 30건이 통과했다.

```bash
make clean && make
./arg --help
make -f tests/Makefile test
```

이번 캡처의 CPU 사용률은 화면을 캡처한 시점의 관측값이다. 성능 실험은 기존 기록을 사용한다.
