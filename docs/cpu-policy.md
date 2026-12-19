# CPU 가중치 정책

## 관련 Issue

- [Issue #14](https://github.com/sys-arg/arg-ubuntu/issues/14)
- [공용 인터페이스 협의 #37](https://github.com/sys-arg/arg-ubuntu/issues/37)
- 선행 [#10](https://github.com/sys-arg/arg-ubuntu/issues/10), [#11](https://github.com/sys-arg/arg-ubuntu/issues/11)과 Activity Log 기반 [#13](https://github.com/sys-arg/arg-ubuntu/issues/13)은 완료 상태를 확인했다.

## 정책 변환과 저장

- [policy_manager.c](../src/policy_manager.c)의 arg_policy_weights()는 프리셋과 Custom 1~99를 검증하고 커널 가중치로 변환한다. arg_policy_from_weights()는 기존 값 쌍을 프리셋 우선으로 해석한다.
- arg_policy_save()와 arg_policy_load()는 기존 State I/O의 안전한 조회 및 원자적 쓰기를 사용한다. 명시적 Custom은 프리셋과 수치가 같아도 모드를 보존한다.
- 저장 파일이 없으면 Balanced를 사용한다. 손상된 값, 미지원 버전, 권한 오류는 실패로 반환한다.

## 커널 적용과 실행 전 확인

- [resource_controller.c](../src/resource_controller.c)의 arg_resource_create()는 저장 정책을 읽는다. arg_resource_apply()는 정책 저장 후 적용하며, 저장 실패 시 커널과 메모리의 desired를 변경하지 않는다.
- arg_resource_prepare()는 초기화·재시작·각 Launch 직전에 사용한다. 양쪽 커널 실측이 desired와 일치할 때만 ARG_OK를 반환한다. 미확인은 ARG_BUSY와 Pending, 확인된 적용 실패는 ARG_FAILED와 Mismatch로 게시한다.
- 기존 #10의 observe·ensure_slices·set_weight·read_weight를 사용한다. 신규 slice에는 desired CPUWeight를 생성 시 전달하고, 기존 소유 slice의 cpu.weight 조회만 ENOENT이면 해당 Unit에 값을 요청한 뒤 같은 경로를 재조회한다.
- 읽기 전후에 소유권, InvocationID, 경로와 inode를 대조한다. 재생성된 Unit에 이전 트랜잭션의 값을 쓰지 않는다.
- 부분 적용 실패 시 변경을 요청한 원래 Unit의 측정된 이전 값으로 복구를 시도한다. 업데이트·읽기·롤백 오류와 롤백 실측 확인 여부를 slice별로 보관한다.
- 응답을 받지 못한 적용·롤백은 Pending으로 유지하며, 새 정책 교체를 막고 같은 desired의 검증·재시도를 제공한다. 양쪽 desired가 실제 관찰되면 요청 오류가 있더라도 실측에 따라 Applied가 된다.
- 파일이 계속 없으면 부모 arg.slice의 cgroup.controllers에서 cpu 제공 여부를 진단한다. 결과의 CPU 제공 여부는 확인 플래그가 참일 때 사용한다.
- arg_resource_log_result()는 복사한 결과를 메인 스레드의 기존 Activity Log에 기록한다. Pending·Applied·Mismatch와 desired, 부모 준비 오류·CPU 진단, 양쪽 실측·적용·롤백 오류를 남긴다. 미확인 값은 Unknown으로 표시한다. 호출자는 시도 완료 또는 상태 변경 시 한 번 게시한다.

## 구현 제안과 연결 계약

- [policy_manager.h](../include/policy_manager.h)와 [resource_controller.h](../include/resource_controller.h)는 #14 모듈의 제안 API다. #37의 공용 타입을 변경하지 않았다.
- 저장 파일은 ARG_STATE_ROOT의 policy-v1.conf이며, ARG_POLICY_V1과 모드 및 Custom 비율을 한 줄로 저장한다. 파일명·형식은 현재 구현 제안이다.
- 정책 저장 후 커널을 변경하고, 롤백 후에도 desired를 보존한다. 부모 slice의 신규 생성 가중치는 100으로 사용한다.
- 선택 모드 보존과 저장·롤백·실측 분리는 [#37의 담당자 동의](https://github.com/sys-arg/arg-ubuntu/issues/37#issuecomment-7302107570)에 맞췄다. 모듈 API와 저장 파일 형식은 후속 연결에서 공유할 구현 제안이다.
- 기존 #10의 동기 D-Bus 계약에 따라 호출을 직렬화한다. manager와 State I/O는 호출자가 소유하고, Controller 잠금을 보유해야 한다. TUI 메인 이벤트 루프와의 비차단 연결은 #22에서 별도 어댑터 및 스레드 소유권 합의가 필요하다.
- Launch는 캐시된 Applied만으로 진행하지 않고, 매번 arg_resource_prepare()의 ARG_OK를 확인해야 한다. 실제 프로그램 실행은 #17의 범위다.

## 자동 검증

Ubuntu 24.04 컨테이너의 일반 사용자로 저장소 복제본 루트에서 실행했다.

```bash
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean
make CFLAGS="-std=c11 -Wall -Wextra -Werror"
make -f tests/Makefile test CFLAGS="-std=c11 -Wall -Wextra -Werror"
./arg --help
```

- 제품 빌드, C 테스트 8개와 Python PTY 테스트 6개가 통과했다.
- [test_arg_policy.c](https://github.com/sys-arg/arg-ubuntu/blob/cb4d3b5cac1edb976bb855b390bd2ee177af6de4/tests/test_arg_policy.c)에서 Custom 전체 범위 저장·복원, 경계·잘못된 입력, 명시적 모드 보존, 재개방, 손상·과대·미지원 버전을 검증했다.
- 의존 모듈의 테스트 대역으로 양쪽 적용·재관찰, 부분 적용 롤백, 롤백 실패, ENOENT 복구 성공·실패, CPU 진단, 권한·숫자 오류, 생성·재생성, 타임아웃 이후 실제 적용 확인을 검증했다.
- 실제 임시 상태 디렉터리의 쓰기 권한을 제거해 저장 실패와 커널 변경 요청 0회를 확인했다.
- 실제 Activity Log에 Pending과 양쪽 오류가 기록되고, 미확인 상태의 과거 숫자가 표시되지 않는 것을 확인했다.
- 정책 및 자원 적용 코드를 포함한 ASan·UBSan 실행과 GCC -fanalyzer 정적 분석이 통과했다.

```bash
gcc -Iinclude -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -g \
  tests/test_arg_policy.c -o /tmp/arg14-sanitized
ASAN_OPTIONS=detect_leaks=1 /tmp/arg14-sanitized
gcc -Iinclude -std=c11 -Wall -Wextra -Werror -fanalyzer \
  -c src/resource_controller.c -o /tmp/arg14-analyzer.o
```

## 실측 검증

- ARG_POLICY_INTEGRATION으로 빌드하는 테스트는 실제 #10의 sd-bus·커널 구현을 연결한다. 기본 테스트의 모의 객체와 구분한다.
- 2026-12-01 Ubuntu 24.04 ARM64 VM 일반 사용자(UID 1000), 실제 User Manager와 cgroup v2에서 실행했다. 아래 명령으로 컨테이너에서 빌드한 실행 파일을 승인된 VM에 전달하고 SHA-256을 대조한 뒤 실행했다.

```bash
gcc -Iinclude -std=c11 -Wall -Wextra -Werror -DARG_POLICY_INTEGRATION \
  tests/test_arg_policy.c -lsystemd -o /tmp/arg14-verify
```

- 최종 파일 SHA-256은 `4643989493af47600bf90ab56b09517a2f3dd07eaa422e25e81cd58a5f9d387d`이며 종료 코드는 0이었다.
- 프로그램이 없는 상태에서 양쪽 100/100을 실측했다. 테스트 scope에서 실행 중인 메인 PID를 그대로 유지하며 325/175로 변경했고, 같은 scope의 PID 집합에 해당 PID가 남아 있음을 확인했다.
- Resource Controller를 다시 만들어 Custom 65:35 선택과 커널 값을 복원했다. 프로그램 종료 후 빈 형제 slice와 부모를 제거·재생성해 저장된 325/175 적용을 확인했다.
- 테스트 소유의 빈 부모 slice에만 DisableControllers=cpu를 설정해 실제 자식 cpu.weight 파일이 없어지는 조건을 만들었다. 같은 파일의 재조회가 ENOENT로 남으면 Pending·ARG_BUSY여서 Launch 조건을 충족하지 않는 것을 확인했다. 설정을 복원한 뒤 저장된 325/175를 재확인했다. 전역 설정·cgroupfs 권한은 변경하지 않았다.
- 테스트 scope의 직접 자식을 회수하고, 테스트가 소유한 slice를 정지했다. 별도 systemctl --user show 조회에서 세 slice의 ActiveState=inactive를 확인했다. 임시 HOME과 전달 파일 및 전송 서버도 정리했다.

## 검증 범위와 후속 연결

- 한쪽 적용 실패·롤백 실패·읽기 권한 오류·잘못된 숫자·ENOENT 복구 성공·타임아웃 후 실제 값 확인은 의존 API에 오류를 주입한 C 테스트로 검증했다. 실제 systemd 응답을 강제로 거부하거나 실제 커널 파일에 잘못된 숫자를 넣는 실측은 수행하지 않았다.
- 실제 프로그램의 Launch 연결은 #17, TUI의 Draft와 결과 표시 연결은 #19, 비차단 Controller와 로그 게시 연결은 #22의 범위다. 이번 변경은 이들이 사용할 정책·자원 API와 검증을 제공한다.

## PR #40 리뷰 보완

- ENOENT 복구 이전 값은 미확인으로 유지하고 rollback_unavailable로 구분한다. 복구 후 값이 읽힌다는 사실을 변경 전 값의 증거로 사용하지 않는다.
- 모든 롤백 요청 후 양쪽 slice를 원래 동일성에 고정하여 다시 읽는다. 제거·재생성은 Pending이다.
- RETRY 요청은 Unit과 목표값을 호출 간 보존한다. 목표 미확인 업데이트에는 반대 방향 롤백을 요청하지 않고, 미확정 롤백이 있으면 재적용을 보류한다. 목표 관찰까지 새 정책과 Launch는 보류한다. 관찰되지 않는 목표나 Unit 교체에서는 대기가 계속될 수 있다.
- 커널 목표값 관찰은 D-Bus 내부 대기 작업 부재를 증명하는 API가 아니다. 자동 시간 만료나 객체 재생성을 요청 취소로 간주하지 않는다.
- 복합 오류와 지연 반영을 테스트 대역으로 검증했다. 상세 사례 및 이번 수정의 검증 범위는 [PR40.md](PR40.md)의 변경 요청 반영 절에 기록했다.

## 미확인 요청 추적 보완

- 부모와 형제 slice 세 개의 미확인 쓰기를 같은 규칙으로 추적한다. 내부 반복도 예외 없이 중복 쓰기를 막으며, 원본 Unit의 동일성과 목표를 함께 관찰한 경우에만 대기를 해제한다. 모든 Applied 경로는 남은 미확인 요청이 없는지 확인한다.
- 비공개 cgroup_manager_internal.h 경계에서 쓰기 전 조회 실패와 쓰기 호출 이후의 불확실성을 구분한다. 기존 공개 #10 API와 오류 타입은 유지한다.
- 네 추가 재현 사례와 실제 libsystemd 모의 피어의 전송 전·후 타임아웃 결과는 [PR40.md](PR40.md)의 2차 변경 요청 반영 절에 기록했다.

## 최종 실측 일관성과 생성 경로

- 미확인 롤백을 재관찰한 다음 rollback_verified를 계산한다. 최종 실측이 변경되거나 원본 Unit을 확인할 수 없으면 이전 복구 확인 플래그를 유지하지 않는다.
- slice 준비 내부 반복에서 생성 API를 호출하기 전에도 미확인 요청을 확인한다. 동일 이름의 생성도 CPUWeight 변경 경로로 취급한다. 기존 다른 slice의 독립적인 ENOENT 복구는 같은 순회에서 진행할 수 있다.
- 71752be 소스와 수정본에 동일한 회귀 테스트를 실행해 실패→성공을 확인했다. 최신 dev 3e8157f 통합 및 전체 회귀 결과는 [PR40.md](PR40.md)의 3차 변경 요청 반영 절에 기록했다.
