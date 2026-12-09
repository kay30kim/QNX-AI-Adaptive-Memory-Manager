# QNX 수동 실행과 Studio 실시간 화면

QEMU 안에서 QNX를 부팅하고, QNX 셸에서 앱을 직접 실행·종료하면서 브라우저의
`memgov studio` 그래프를 관찰한다. `report.html`은 실행 화면이 아니다.
새 진입점은 `start-manual-qnx.ps1`과 `start-manual-studio.ps1`이다.
자동 벤치마크를 실행할 필요는 없다.

| 화면 | 역할 | 직접 조작하는 것 |
| --- | --- | --- |
| PowerShell 1 → QNX `#` 셸 | QEMU와 QNX OS | 앱 시작·종료, 부하 생성 |
| PowerShell 2 | Windows의 Studio 서버 | 시작과 종료, 기록 위치 확인 |
| 브라우저 | 실시간 Studio | 그래프, Planning, Ask AI once, 시나리오 선택 |
| 선택 사항: PowerShell 3 → SSH | 두 번째 QNX 셸 | 앱 로그나 `memgovctl top` 관찰 |

## 1. QNX 부팅

PowerShell 첫 번째 창에서:

```powershell
Set-Location 'C:\Users\chaeh\Desktop\Kay\QNX-AI-Adaptive-Memory-Manager'
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\start-manual-qnx.ps1
```

처음에는 최신 QNX 실행 파일과 수동 실습용 이미지를 빌드한다. 부팅 뒤
`QNX manual lab ready. No applications have been started.`와 `#`를 기다린다.
이때 실행되는 관리 구성 요소는 `memgov-guard`와 `memgov`이고 앱은 아직 없다.
같은 창에 앞으로 입력하는 `run-nav` 등의 명령은 **QNX 명령**이다.

기존 `run-memory-workload.cmd`는 네트워크 없는 별도 이미지다. 새 Studio에는
이 문서의 VM을 연결한다. 이미 다른 VM이 2222 포트를 사용하면 새 VM 명령에
`-Port 2232`를 붙인다. 실행 중인 다른 VM을 자동으로 종료하지 않는다.
VM은 기존 디스크에 `-snapshot`을 사용한다. 종료하면 게스트 변경 사항은 사라진다.

## 2. Studio 열기

두 번째 PowerShell 창에서:

```powershell
Set-Location 'C:\Users\chaeh\Desktop\Kay\QNX-AI-Adaptive-Memory-Manager'
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\start-manual-studio.ps1 -Observe
```

Studio를 빌드하고 브라우저를 연다. 기본 주소는 `http://127.0.0.1:8765/`이다.
포트가 사용 중이면 Studio가 출력하는 실제 주소를 사용한다.
실행 파일은 세션별 `.build/manual-studio` 폴더에 복사한 뒤 실행하므로 새 빌드의
출력 파일을 잠그지 않는다. 이전 방식으로 이미 켜둔 Studio 때문에 빌드에서
`memgov-studio.exe`의 `Access is denied (os error 5)`가 발생하면, QNX는 그대로 두고
Studio 창만 종료한 뒤 다시 시작한다. 최신 빌드가 이미 있으면 `-NoBuild`로 바로 연다.
`-Observe`는 host Planning을 끈 상태로 시작한다. **QNX memgov 규칙은 계속 적용된다.**
이 상태를 관리 기능이 전혀 없는 baseline이라고 부르면 안 된다.

실제 OpenAI는 호스트의 `OPENAI_API_KEY`가 있을 때만 연결된다. 시작 로그의
`Real OpenAI: ready/off`를 확인한다. 키는 게스트로 보내지 않으며 화면에 출력하지 않는다.
`-NoApi`를 붙이면 키가 있어도 실제 API를 사용하지 않는다.
시작하거나 Planning을 켜는 것만으로 유료 요청이 발생하지 않는다.

## 3. 앱을 직접 실행하고 그래프 관찰

첫 번째 창의 QNX `#`에서 순서대로 입력한다:

```sh
run-safety --requests 9000 > /tmp/manual-safety.log 2>&1 &
run-nav --requests 9000 > /tmp/manual-nav.log 2>&1 &
run-media --requests 9000 > /tmp/manual-media.log 2>&1 &
```

세 앱은 약 3분 동안 요청을 처리한다. Studio의 `Managed processes`에서
`safety-ui`, `nav-cache`, `media-cache`가 나타나는지 본다. 각각 critical, normal,
background 클래스다. 그래프는 QNX의 프로세스 private memory이며 캐시 payload
용량과 정확히 같지는 않다. Windows의 QEMU 작업 집합도 아니다.

30초 정도 요청을 처리하게 둔 뒤 같은 QNX 셸에서:

```sh
run-pressure
```

메모리 부하가 올라갔다 내려가는 동안 `Free RAM`, 압력 단계, 앱별 메모리와 cap을
관찰한다. `Planning off`를 눌러 `Planning on`으로 바꾸면 Windows Solver가 제어한다.
다시 끄면 host lease를 반환하고 QNX 규칙으로 돌아간다.

실제 AI를 시험할 때는 앱들이 실행 중이고 Planning이 켜진 상태에서
`Ask AI once`를 한 번 누른다. 요청 중에도 Solver는 계속 동작한다.
상태의 `rejected / no_meaningful_improvement`는 제안이 Solver보다 낫지 않아
적용하지 않았다는 뜻이다. `confirmed`는 QNX 정책 적용 확인이며 **실측 메모리
절감의 증명은 아니다**. `Mock (demo)`는 외부 AI가 아닌 로컬 시연용 알고리즘이다.

앱의 캐시 hit/miss/reclaim 결과는 종료 후 아래 로그에서 확인한다:

```sh
cat /tmp/manual-nav.log
cat /tmp/manual-media.log
```

이 앱들은 실제 외부 서버에서 지도를 다운로드하는 서비스가 아니라 합성 캐시 부하다.
아래의 기존 cockpit/OTA 시나리오도 메모리 부하·파일 검증 시연이다.

## 4. 비교군을 함께 보여주는 영상

같은 앱의 실행 중간에 Planning만 바꾸면 시간대와 캐시 상태가 달라진다.
비교에는 Studio 아래쪽 `Scenario battery`의 **동일 시나리오를 처음부터 두 번** 실행한다.
수동 앱을 먼저 종료한다:

```sh
reset-manual-apps
```

1. `Digital cockpit: leak + OTA burst`를 선택한다.
2. 모드를 `baseline (dry-run)`으로 고르고 `Run on the VM`을 누른다.
3. 60초 동안 캐시 증가, OTA 부하, Free RAM, cluster 프레임을 촬영한다.
4. 완료 후 동일 시나리오에서 `managed`를 선택해 다시 실행한다.
5. 같은 시간대의 peak memory, 최소 Free RAM, 메모리로 잃은 프레임과 완료 여부를 비교한다.

이 모드는 매 실행마다 governor와 앱을 재시작한다. baseline은 memgov가 관찰만 하고,
managed는 QNX 규칙과 host planner가 제어한다. 따라서 이 차이는 **전체 관리 기능의
효과**이며 OpenAI 단독 효과가 아니다. 자동 유료 AI 요청은 하지 않는다.
기존 시나리오 앱은 새 AI 제어에 필요한 health 형식을 모두 제공하지 않는다.
실제 `Ask AI once` 시험은 3번의 수동 캐시 앱으로 진행한다.

짧고 명확한 용량 비교에는 `The same OTA verification inside a 2 MiB budget`를
각 모드로 실행한다. 동일 파일·동일 CRC·전체 처리 바이트를 유지하면서 메모리와 처리
시간을 비교한다. 이 절감은 memgov의 고정 예산 효과다.
영상에는 실행한 모드, 결과와 그래프를 함께 보이고 실패한 실행도 그대로 구분한다.

시나리오는 자체 governor 설정을 사용한다. 시나리오 종료 후 다시 3번의 수동 캐시/AI
실습을 하려면 Studio와 수동 VM을 종료하고 1번부터 새 세션으로 시작한다.

## 5. 선택 사항: 관찰 전용 QNX 셸

세 번째 PowerShell에서:

```powershell
Set-Location 'C:\Users\chaeh\Desktop\Kay\QNX-AI-Adaptive-Memory-Manager'
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\start-manual-studio.ps1 -Shell
```

연결된 QNX 셸에서 `memgovctl top`을 실행한다. `Ctrl+C`로 top을 끝내고 `exit`로
SSH만 종료한다. VM은 유지된다. SSH 주소·키·host key는 세션 파일에서 자동으로 읽는다.

## 종료와 기록

Studio PowerShell에서 `Ctrl+C`, QEMU 창에서 `Ctrl+A`를 누른 뒤 `X`를 누른다.
호스트가 끊기면 QNX lease가 만료되어 host 제어가 해제된다.
Studio 텔레메트리는 `measurements/manual-studio`에, 요청별 API 근거는 같은 폴더의
`*-api` 하위 폴더에 저장된다. API 호출·후보 검증 기록과 실제 적용 확인은 구분한다.
게스트 `/tmp` 로그는 VM 종료 전에 필요하면 별도로 복사한다.

빌드를 마친 다음에는 두 시작 스크립트에 `-NoBuild`를 붙여 다시 빌드하는 시간을 줄일
수 있다. 소스를 수정했으면 빌드를 생략하지 않는다.

## 수동 경로 검증 기록 (2026-12-08, 호스트 날짜)

Windows launcher/adapter 테스트 38개와 Studio release 테스트 59개가 통과했다
(기존 ignored 1개 별도). 실제 snapshot VM에서 SSH, 세 앱의 class/health 보고,
600 MiB 부하의 LOW→OK 복귀, 브라우저 그래프와 Planning off의 lease 반환을 확인했다.
시작 시 API 요청 수는 0이었다. 명시적인 1회 요청은 3,812 ms/958 tokens로 유효한
후보를 반환했지만 `no_meaningful_improvement`로 거절됐다. AI 적용·절감 사례가 아니다.

동일 Studio의 Scenario battery 경로로 다음 비교도 완료했다:

| 시나리오 | baseline | managed |
| --- | ---: | ---: |
| OTA budget: private memory | 8,949,760 B | 1,282,048 B |
| OTA budget: 처리 바이트 / CRC32 | 8,388,645 / 3953109707 | 8,388,645 / 3953109707 |
| Cockpit: 메모리 부족으로 잃은 프레임 | 1,726 | 0 |
| Cockpit: CRITICAL 체류 시간 | 31.50 s | 0 s |

두 managed 실행은 각 시나리오의 기대 조건을 모두 통과했다. baseline은 비교군으로
기록되므로 `pass` 표시가 메모리 부족이 없었다는 뜻은 아니다. 이 수치는 고정 예산과
QNX 규칙/Solver를 포함한 관리 효과이며 OpenAI 효과가 아니다. Windows 측 실행 기록은
`measurements/manual-studio/20261209-000441-ota-budget-baseline`,
`20261209-000505-ota-budget-managed`, `20261209-000529-cockpit-baseline`,
`20261209-000647-cockpit-managed`에 있다. 폴더 시각은 UTC다.
수동 경로 확인은 전체 30회 장기 캠페인의 남은 RPC 문제 해결을 뜻하지 않는다.
