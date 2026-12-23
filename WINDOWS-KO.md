# CokacRemote Windows판 (비공식)

이 PC(Windows)를 Tailscale 안의 다른 기기 브라우저에서 조작하기 위한 개인용 빌드입니다.
CokacRemote 1.1.0(Windows 코드가 남아 있는 마지막 버전)에 TailRemote 2.4.0을 합쳤습니다.
원 제작자의 공식 배포판이 아니며 라이선스는 AGPL-3.0입니다.

## 사용법

1. CokacRemote 창 하단이나 `cokacremote password`로 원격 비밀번호를 설정합니다(8자 이상). 설정 전에는 모든 원격 접속이 거부됩니다.
2. 접속할 기기에 Tailscale을 설치하고 같은 계정으로 로그인합니다.
3. 그 기기의 브라우저에서 `cokacremote url`이 알려 주는 주소를 열고 비밀번호를 입력합니다.

| 명령 | 기능 |
|---|---|
| `cokacremote start` / `stop` | 시작 / 종료 |
| `cokacremote status` | 주소, 화면, 접속 상태 |
| `cokacremote password` | 비밀번호 설정·변경(기존 접속은 모두 끊김) |
| `cokacremote log [N]` | 최근 로그인·접속 기록 |

## 원본과 다른 점

- **TailRemote 2.4.0 반영:** 이진 입력·제어 통신, 전송 간격 조정, 화면 캡처 안정화, 터치 조작 개선.
- **Intel 하드웨어 H.264 수정:** Intel 그래픽에서 H.264 인코딩이 항상 소프트웨어로 떨어지던 원본 버그를 고쳤습니다.
- **새로고침 시 로그인 유지:** 같은 탭을 15초 안에 새로고침하면 비밀번호를 다시 묻지 않습니다. 토큰은 새로고침하는 순간에만 그 탭의 sessionStorage에 있으며, 다른 탭과 공유되지 않습니다. 탭을 닫고 15초 안에 "닫은 탭 다시 열기"를 하면 브라우저에 따라 로그인이 이어질 수 있습니다. 공용 기기에서는 로그아웃 버튼을 누르세요.
- **접속 기록:** `C:\ProgramData\CokacRemote\access.log`에 로그인 성공·실패·차단, 접속 시작·종료, 비밀번호 변경을 남깁니다. 비밀번호, 화면, 입력 내용, 파일 이름은 기록하지 않습니다.
- **Tailscale 전용:** 암호화되지 않는 LAN 직접 연결과 LAN 기기 이름 알림(mDNS)은 꺼져 있습니다.
- **자동 업데이트 없음.**

## 빌드

Visual Studio 2022 C++ Build Tools, Windows 11 SDK, CMake, Python 3이 필요합니다.

```powershell
.\windows\release.ps1 -Version 1.4.0
```

설치 파일은 `dist` 폴더에 생깁니다. 1.4.0은 이 개인용 빌드의 번호이며 원 제작자의 버전과 무관합니다.
다른 사람이 접속하게 하려면 AGPL-3.0 13조에 따라 수정한 소스를 제공해야 합니다(접속 화면의 소스 링크도 변경).
