# Ubuntu 빌드·회귀 검증 기록

## 범위와 검증 소스

[Issue #61](https://github.com/sys-arg/arg-ubuntu/issues/61)에 따라 기존 Makefile의 기본 자동 빌드와 개발 회귀를 확인한다. 실제 GUI·User Manager·cgroup 인수는 [Issue #62](https://github.com/sys-arg/arg-ubuntu/issues/62)의 범위다.

| 항목 | 이번 기록 |
| --- | --- |
| 검증일 | 2026-12-20 |
| 검증한 dev 커밋 | `e70dde461ff06b97c5b2004375aff243e84a5f3a` |
| 소스 준비 | 위 커밋의 `git archive`를 빈 디렉터리에 해제 |
| 포함한 변경 | 종료 처리 수정 PR #58, Run 진단 PR #65, 수동 설치 안내 PR #70, 제출 README PR #68을 포함한 dev |
| 미포함 변경 | 성능 측정 [PR #56](https://github.com/sys-arg/arg-ubuntu/pull/56): #24의 별도 작업 |
| 빌드 검수 후보 | 기본 빌드·전체 회귀·엄격 빌드·Help 확인. 실제 GUI 인수와 main 릴리즈는 각각 #62와 #64에서 추적 |

이번 검수에서는 루트 [Makefile](../Makefile)과 [tests/Makefile](https://github.com/sys-arg/arg-ubuntu/blob/8c91a04f4f44387dcfa8190bc87115c9f91c6f40/tests/Makefile)의 결함을 발견하지 않아 수정하지 않았다. 문서의 SHA는 실제 검증한 소스 기준이며, 이 기록을 추가한 문서 커밋의 SHA와 구분한다.

## 검증 환경

Ubuntu 24.04.5 LTS ARM64 컨테이너의 일반 사용자 UID/GID 1000에서 실행했다. macOS 호스트용 빌드 결과가 아니다. 기존 컨테이너의 도구·패키지를 사용했으며 이번 작업에서 시스템 패키지를 설치하지 않았다.

| 항목 | 확인한 값 |
| --- | --- |
| 아키텍처 | `aarch64`, GCC 대상 `aarch64-linux-gnu` |
| GCC | Ubuntu 13.3.0-6ubuntu2~24.04.1 |
| GNU Make | 4.3 |
| Python | 3.12.3, 개발 PTY 테스트에만 사용 |
| pkg-config | 1.8.1 |
| libsystemd | 255 |
| ncursesw | 6.4.20240113 |
| libarchive | 3.7.2 |
| libcurl | 8.5.0 |
| OpenSSL | 3.0.13 |
| json-c | 0.17 |

의존성 확인 명령의 반환값은 `0`이었다. 버전 나열 순서는 다음 명령의 모듈 순서와 같다.

```bash
id
cat /etc/os-release
uname -m
gcc --version
make --version
python3 --version
pkg-config --version
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
pkg-config --modversion libsystemd ncursesw libarchive libcurl openssl json-c
```

## 깨끗한 소스 준비와 기본 빌드

검증한 커밋의 추적 파일만 빈 디렉터리로 전달했다. 기존 바이너리·오브젝트나 미커밋 변경은 가져오지 않았다. 아래는 같은 소스를 준비하는 명령이다. Ubuntu에서 저장소 루트를 기준으로 Bash에서 실행할 수 있다.

```bash
set -euo pipefail
verified_commit=e70dde461ff06b97c5b2004375aff243e84a5f3a
build_dir=$(mktemp -d /tmp/arg-build-check.XXXXXXXX)
git archive --format=tar "$verified_commit" | tar -xf - -C "$build_dir"
cd "$build_dir"
pkg-config --exists libsystemd ncursesw libarchive libcurl openssl json-c
make clean
make
test -x arg
test ! -e tests/.build
./arg --help
make -f tests/Makefile test
```

실제 실행은 호스트에서 동일한 `git archive`를 Ubuntu 컨테이너의 빈 작업 디렉터리에 전달한 뒤, 그 디렉터리에서 일반 사용자로 수행했다.

| 명령·확인 | 반환값 | 관찰 결과 |
| --- | --- | --- |
| `make clean` | 0 | 제품 출력 `arg`, `build/` 정리 |
| 인자 없는 `make` | 0 | C11·`-Wall -Wextra`, pkg-config 라이브러리·pthread를 사용해 루트 `arg` 생성 |
| `test -x arg` | 0 | 실행 가능한 제품 파일 확인 |
| `test ! -e tests/.build` | 0 | 기본 제품 빌드가 개발 테스트를 생성·실행하지 않음 |
| `./arg --help` | 0 | `Usage: arg [--help]` 출력 |
| `make -f tests/Makefile test` | 0 | C 테스트 17종, PTY 30건 통과 |

PTY는 CLI 4건, Controller 5건, Layout 2건, Screens 19건이다. C 테스트 17종은 테스트 실행 파일 수이며 개별 assertion 수가 아니다.

제품의 기본 타깃은 `all: arg`다. `src/*.c`를 `build/*.o`로 컴파일하며 `.d` 의존성 파일을 사용한다. 개발 테스트는 별도 `tests/Makefile`의 `test-c`, `test-pty`로 실행하고 출력은 `tests/.build/`에 둔다. 기본 `make`에는 Python이 필요하지 않다.

## 엄격 빌드와 의존성 오류

전체 회귀 이후 제품 출력을 지우고 경고를 오류로 취급해 다시 빌드했다.

```bash
make clean
make CFLAGS="-std=c11 -Wall -Wextra -Werror"
./arg --help
make -q
readelf -h arg
```

모두 반환값 `0`이었다. 엄격 빌드는 경고 없이 통과했고 Help 출력은 동일했다. 바이너리는 `ELF64`, `AArch64`로 확인했다. `CFLAGS` 변경을 검증할 때에는 이전 오브젝트가 재사용되지 않도록 `make clean`을 먼저 실행한다.

의존성 부재 검증은 2026-12-18에 수행한 결과다. 12월 19일과 20일의 후보에서 아래 두 Makefile이 동일함을 확인해 해당 기록을 유지했다. 제품 작업 디렉터리가 아닌, Makefile만 복사한 별도 빈 디렉터리에서 `PKG_CONFIG=false`로 모의했다. 실제 패키지를 제거하지 않았다.

```bash
make PKG_CONFIG=false
make clean PKG_CONFIG=false
```

첫 명령은 반환값 `2`로 실패하며 다음 안내를 출력했다. 제품 바이너리는 생성하지 않았다. 두 번째 `clean` 명령은 반환값 `0`이었다. 이 첫 실패는 의도한 오류 동작의 확인이며 정상 제품 빌드의 성공 결과와 구분한다.

```text
Missing pkg-config dependencies. Required modules are libsystemd ncursesw libarchive libcurl openssl json-c.
```

검증한 파일의 SHA-256은 다음과 같다.

```text
4e1ab476aa926733a8b49e2011d1e1f69892ead6f94df1d26007b5fafef75083  Makefile
01eae91ae0ef828ffc37f0da6746a6412e3ee01f838dba2ac03b8904706300d1  tests/Makefile
```

12월 19일의 이전 후보 `cb4d3b5`는 C 실행 파일 17종과 PTY 29건을 통과했다. 12월 20일 후보에는 수동 설치 안내를 검증하는 PTY 1건이 추가됐다.

## 검증 경계와 후속 인수

- C 테스트는 필요한 GUI 프로브·User Manager·cgroup 백엔드에 대체 구현을 사용하고, 일부 프로세스 검증에는 실제 fork/exec·procfs를 사용한다. PTY 성공은 화면·입력·Resize와 Controller 계약 검증이다.
- 이 컨테이너에는 GUI 디스플레이와 사용자 D-Bus 소켓이 없다. 실제 Codex·Chrome GUI 창, User Manager, 실제 cgroup 소속·CPUWeight·Monitor·종료 인수는 실행하지 않았다. [Issue #62](https://github.com/sys-arg/arg-ubuntu/issues/62)에서 통합 후보로 확인한다.
- 이 기록의 자동 회귀는 Ubuntu ARM64 컨테이너에서 실행했다. UTM X11 일반 사용자 세션에서도 동일 SHA의 `make -s -j4`가 성공했다. x86_64 빌드는 이번 검수 범위에 포함되지 않았다.
- [Issue #57](https://github.com/sys-arg/arg-ubuntu/issues/57)의 두 Lifecycle 수정이 PR #58로 병합된 뒤, 위 dev SHA의 깨끗한 사본에서 빌드·전체 회귀·엄격 빌드·Help를 다시 확인했다. 현재 후보의 빌드 차단 결함은 발견하지 않았다. 다만 원본 UTM Registry 실패의 원인은 아직 미확정이며 #57·#62에서 추적한다. 컨테이너 회귀 통과만으로 UTM 원인 해소나 전체 제출 준비 완료를 선언하지 않는다.
- 향후 제품 소스·Makefile·테스트가 바뀌면 그 변경이 통합된 후보 SHA에서 이 절차를 다시 수행해야 한다. 성능평가 자료와 main Release 준비는 각각 #24와 #64에서 관리한다.
- 현재 dev의 GitHub `Validate PR`은 Git 규약 검사다. `.github/workflows/dev-tests.yml`은 현재 커밋에 없으며, 이 문서의 C·PTY 결과는 수동 실행한 결과다. main 대상 `Validate submission`의 제품 빌드 검사와도 구분한다.
- 이번 변경은 검증 문서만 추가하므로 별도 sanitizer·정적 분석을 반복하지 않았다. 제품 소스·Makefile·공개 API의 변경은 없다.
