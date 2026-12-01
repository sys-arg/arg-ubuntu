# Issue #14 CPU 가중치 정책 변경 기록

## 관련 Issue

- [Issue #14](https://github.com/sys-arg/arg-ubuntu/issues/14)
- 선행 [#10](https://github.com/sys-arg/arg-ubuntu/issues/10), [#11](https://github.com/sys-arg/arg-ubuntu/issues/11), 로그 기반 [#13](https://github.com/sys-arg/arg-ubuntu/issues/13)
- [공용 계약 협의 #37](https://github.com/sys-arg/arg-ubuntu/issues/37)

## 구현한 기능

### 선택 모드와 원하는 정책 저장

- 동작 — 프리셋 및 Custom 1~99를 가중치로 변환하고 선택 모드를 보존한다. 저장이 끝난 뒤 커널 적용을 시작하며 저장 실패 시 기존 desired와 커널 값을 유지한다.
- 사용 기술 — C11 정수 검증과 엄격한 버전별 텍스트 파싱, 기존 State I/O의 안전한 읽기·원자적 쓰기를 사용한다.
- 핵심 코드 — [src/policy_manager.c](../src/policy_manager.c)의 arg_policy_weights(), arg_policy_from_weights(), arg_policy_load(), arg_policy_save()

### 실측 기반 적용과 부분 복구

- 동작 — 양쪽 실측이 desired와 일치할 때 Applied로 판정한다. 부분 실패 시 원래 Unit의 이전 실측값으로 복구를 요청하고 slice별 업데이트·조회·롤백 결과를 보관한다. PID와 scope를 재시작하지 않는다.
- 사용 기술 — 기존 #10의 sd-bus 기반 observe·ensure_slices·set_weight와 cgroup v2 cpu.weight 읽기를 사용한다. InvocationID·경로·inode를 재검사한다.
- 핵심 코드 — [src/resource_controller.c](../src/resource_controller.c)의 arg_resource_apply(), arg_resource_prepare(), read_weight(), same_unit()

### 초기화·재생성과 오류 보고

- 동작 — 초기화·재실행·Launch 직전에 저장 정책으로 양쪽 slice를 준비한다. 소유 slice의 cpu.weight가 ENOENT일 때만 값을 요청하고 같은 파일을 다시 읽는다. 계속 누락되면 부모의 CPU 제공 여부를 진단하고 Pending으로 실행을 보류한다.
- 사용 기술 — D-Bus uint64 CPUWeight, cgroup.controllers 조회, 기존 Activity Log의 복사 기록을 사용한다. 로그 게시 함수는 메인 스레드에서 복사한 결과를 받는다.
- 핵심 코드 — [src/resource_controller.c](../src/resource_controller.c)의 prepare_slices(), diagnose_cpu(), arg_resource_log_result()

## 주요 변경 사항

- [include/policy_manager.h](../include/policy_manager.h), [include/resource_controller.h](../include/resource_controller.h) — 모듈 입력·반환값·소유권·직렬 호출·실행 전 확인 계약을 제공한다.
- [src/policy_manager.c](../src/policy_manager.c), [src/resource_controller.c](../src/resource_controller.c) — 정책 저장 및 실제 커널 적용을 구현한다.
- [tests/test_arg_policy.c](../tests/test_arg_policy.c) — 변환·저장·오류 주입 테스트와 명시적 ARG_POLICY_INTEGRATION 실측 빌드를 제공한다.
- [cpu-policy.md](cpu-policy.md) — 구현 제안, 연결 계약, 실행 명령과 실제 검증 범위를 기록한다.
- 기존 공용 타입·다른 모듈·제품 빌드 정의는 수정하지 않았다. 루트 및 테스트 Makefile의 자동 소스 등록을 사용한다. 새 라이브러리는 없다.
- 정책 의미는 #37의 합의 내용을 따른다. 공개 UI 타입과의 변환, 비차단 호출 어댑터, 실제 Launch 및 화면 연결은 각 후속 이슈에서 수행한다.

## 검증 결과

- 기준 origin/dev의 6b01efc에서 시작한 feature/14-cpu-policy 브랜치다. 필수 선행 이슈의 CLOSED/COMPLETED 상태와 최신 #14 본문을 확인했다.
- Ubuntu 24.04 ARM64 컨테이너 일반 사용자에서 의존성 점검, clean 빌드, -Wall -Wextra -Werror, C 테스트 8개, Python PTY 6개, ./arg --help가 통과했다. 로그 보완 후 영향을 받는 빌드와 전체 회귀 테스트도 통과했다.
- Custom 전체 1~99, 프리셋, 명시적 Custom 모드, 잘못된 입력·손상된 저장 파일, 재개방, 저장 권한 실패 및 적용 요청 0회를 확인했다.
- 오류 주입으로 한쪽 적용 실패·롤백 실패·재생성 경쟁·ENOENT 재확인 성공 및 실패·권한 및 파싱 오류·타임아웃 후 실제 적용 확인·Pending 중 새 요청 차단을 확인했다. 실제 Activity Log의 상태와 양쪽 원인 및 Unknown 표시도 확인했다.
- ASan·UBSan과 누수 검사, GCC -fanalyzer가 통과했다.
- Ubuntu 24.04 VM 일반 사용자에서 실제 systemd·cgroup v2 통합 실행이 종료 코드 0으로 통과했다. 기본값 초기화, 실행 중 PID 보존과 325/175 실측, 저장 선택 재개방, 빈 slice 재생성, 실제 CPU 파일 누락 시 Pending과 복구를 확인했다.
- 테스트가 소유한 scope·slice와 임시 파일을 정리했고 별도 조회에서 slice 비활성을 확인했다. 실제 systemd 거부·롤백 거부·잘못된 커널 숫자 실측은 수행하지 않았으며 해당 분기는 오류 주입 테스트 결과로 구분한다.
- 실제 실행 명령, 최종 검증 파일의 SHA-256과 후속 연결 범위는 [상세 검증 기록](cpu-policy.md)에 있다.
- 2차 검증에서 최신 #14와 #37 합의, origin/dev 기준 변경 및 미추적 파일을 대조했다. PR 생성 시 실제 번호로 파일명을 바꾼다.
