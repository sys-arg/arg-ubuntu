# v1.0.0 제출 릴리스

## 관련 Issue

[Issue #64](https://github.com/sys-arg/arg-ubuntu/issues/64) · [제출 준비](https://github.com/sys-arg/arg-ubuntu/issues/59) · [사용성 개선 기록](PR72.md)

## 구현한 기능

- 제품의 [Makefile](../Makefile), `src/`, `include/`는 검증한 개발 커밋 [8c91a04](https://github.com/sys-arg/arg-ubuntu/tree/8c91a04f4f44387dcfa8190bc87115c9f91c6f40)과 일치한다. Ubuntu 일반 사용자 세션에서 기본 `make`로 ARG를 빌드하고 `./arg`로 TUI를 연다.
- Git으로 기존 main `49db0db`에서 제출 트리를 구성했다. 개발 테스트와 전용 CI는 개발 커밋에서 재현할 수 있다.

## 주요 변경 사항

- [README](../README.md)에 제출 버전, 설치와 빌드, 실제 사용 순서, 성능 측정 결과와 한계가 있다. 개발 테스트 파일을 가리키던 11개 문서 링크는 개발 커밋에 고정했다.
- 공통 문서와 메타데이터는 dev의 상태를 반영했다. 종전 뼈대 릴리스의 기록은 [당시 PR #32 문서](https://github.com/sys-arg/arg-ubuntu/blob/49db0db55f58e6d9201065ea2d2fe3e70f181135/docs/PR32.md)에서 확인할 수 있다.

## 검증 결과

- Ubuntu 24.04 ARM64 일반 사용자로 위 dev 커밋의 깨끗한 트리에서 다음 명령을 실행했다. 의존성 6개, 클린 빌드, Help, C 테스트 실행 파일 17종과 PTY 30건이 통과했다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean && make
./arg --help
make -f tests/Makefile test
```

- 제출 후보 `a7249f6`는 Ubuntu ARM64 독립 디렉터리에서 클린 빌드, Help 및 `make -q`가 성공했다. 저장소 내 상대 링크의 대상 파일을 확인했고 `git diff --check`를 통과했다.
- 같은 후보를 UTM Ubuntu 24.04 X11에서 새로 복제해 일반 사용자로 클린 빌드·Help·초기 화면을 확인했다. Registry는 2/4 Ready를 표시했다. 별도 Codex 로그인 창과 Chrome 창이 열렸고 Active Programs는 2였다. Chrome 실행 시 Busy로 거절된 입력과 앞서 성공한 Run을 구별하는 문구가 표시됐고 수동 재시도로 창이 열렸다. 전체 종료도 Busy 후 수동 재시도로 완료됐다. 두 창이 닫히고 셸 종료 코드 0과 Controller 잠금 재획득을 확인했다.
- CPU 정책 성능 수치는 [README 성능 평가](../README.md#성능-평가)에 기록한 별도 커밋의 실측이다. Codex 온라인 인증과 모델 응답은 시험하지 않았다. 최종 main 커밋과 태그의 동일성, 기본 주소 새 복제 검수는 [릴리스 이슈](https://github.com/sys-arg/arg-ubuntu/issues/64)에 기록한다.
