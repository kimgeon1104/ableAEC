---
title: 빌드 및 설치
aliases: [빌드 가이드, Build]
tags: [build, cmake, juce]
---

# 빌드 및 설치

[[README|AbleAEC]]는 CMake + JUCE 8.0.4 로 빌드합니다. JUCE는 configure 시 자동으로 내려받습니다 (기존 체크아웃이 있으면 `-DJUCE_DIR=<경로>`).

## 요구 사항

- CMake 3.22 이상, C++17 컴파일러
- Git (JUCE 자동 다운로드용)

## Linux

Ableton Live는 Linux를 지원하지 않으므로, Linux 빌드는 테스트 및 Linux DAW(Bitwig, REAPER 등)용입니다.

```bash
sudo apt-get install -y ninja-build libasound2-dev libx11-dev libxrandr-dev \
  libxinerama-dev libxcursor-dev libxext-dev libfreetype-dev libfontconfig1-dev
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

## Windows

Visual Studio 2022 이상 (C++ 데스크톱 개발 워크로드) 필요.

```powershell
cmake -S . -B build -A x64   # 설치된 최신 Visual Studio를 자동 선택
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

결과물:
- 플러그인: `build\AbleAEC_artefacts\Release\VST3\AbleAEC.vst3` → `C:\Program Files\Common Files\VST3\` 에 복사
- AbleVoice: `build\AbleVoice_artefacts\Release\VST3\AbleVoice.vst3` → 같은 폴더에 복사
- 앱: `build\AbleAEC_artefacts\Release\Standalone\AbleAEC.exe` (아무 위치에서 실행)

## macOS

Xcode 필요.

```bash
cmake -S . -B build -G Xcode "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64"
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

결과물 및 설치 위치:

| 형식 | 빌드 결과 | 설치 위치 |
| --- | --- | --- |
| VST3 | `build/AbleAEC_artefacts/Release/VST3/AbleAEC.vst3` | `~/Library/Audio/Plug-Ins/VST3/` |
| VST3 (AbleVoice) | `build/AbleVoice_artefacts/Release/VST3/AbleVoice.vst3` | `~/Library/Audio/Plug-Ins/VST3/` |
| AU (AbleVoice) | `build/AbleVoice_artefacts/Release/AU/AbleVoice.component` | `~/Library/Audio/Plug-Ins/Components/` |
| AU | `build/AbleAEC_artefacts/Release/AU/AbleAEC.component` | `~/Library/Audio/Plug-Ins/Components/` |
| 앱 | `build/AbleAEC_artefacts/Release/Standalone/AbleAEC.app` | `/Applications` 등 아무 곳 |

GitHub Actions 결과물처럼 인터넷에서 받은 서명되지 않은 플러그인은 격리 속성을 지워야 Live가 로드합니다.

```bash
xattr -dr com.apple.quarantine ~/Library/Audio/Plug-Ins/VST3/AbleAEC.vst3
xattr -dr com.apple.quarantine ~/Library/Audio/Plug-Ins/Components/AbleAEC.component
```

## Ableton Live에서 인식시키기

1. `Preferences → Plug-ins` 에서 **Use VST3 Plug-in System Folders** 켜기 (macOS는 AU도 켜기)
2. **Rescan** 클릭
3. 브라우저 `Plug-ins` 아래 `ableAEC → AbleAEC` 확인

이후 설정은 [[ableton-setup|Ableton 설정 가이드]] 참고.

## UI 글꼴

한국어 화면용 글꼴 `resources/fonts/AbleAECUiKR-{Regular,Bold}.ttf` 는 AbleAEC와 AbleVoice가 함께 쓰며, 나눔고딕(SIL OFL 1.1, `resources/fonts/OFL.txt`)에서 **UI에 쓰는 글자만 남긴 서브셋**입니다 (각 약 75 KB). OFL 규정상 수정본은 원래 이름(Nanum)을 쓸 수 없어 `AbleAEC UI KR` 로 이름을 바꿨습니다.

`src/plugin/UiStrings.h` 나 `src/voice/VoiceStrings.h` 의 한국어 문구를 바꾸면 글꼴을 다시 만들어야 합니다. CI는 `--check` 로 빠진 글자가 있으면 실패합니다.

```bash
sudo apt-get install -y fonts-nanum
python3 -m pip install fonttools
python3 tools/make_ui_font.py          # 다시 만들기
python3 tools/make_ui_font.py --check  # 빠진 글자 검사
```

## CI 빌드

`.github/workflows/build.yml` 이 push / PR 마다 Linux · Windows · macOS 에서 빌드하고 테스트를 돌립니다. 각 실행의 **Artifacts** 에서 `AbleAEC-windows`, `AbleAEC-macos` 를 받아 바로 설치할 수 있습니다.

## 릴리스

`.github/workflows/release.yml` 이 세 OS 빌드·테스트를 돌린 뒤 OS별 zip(`AbleAEC-windows.zip`, `AbleAEC-macos.zip`, `AbleAEC-linux.zip`)을 GitHub 릴리스에 올립니다. 릴리스 설명은 `.github/release-notes/<태그>.md` 에서 가져옵니다.

- `v*` 태그를 push 하거나
- Actions → **release** → **Run workflow** 에서 태그(예: `v0.1.0`)를 입력하면 선택한 커밋에 태그를 만들고 릴리스합니다.

새 버전을 낼 때는 `CMakeLists.txt` 의 `project(AbleAEC VERSION …)` 와 릴리스 노트 파일을 먼저 맞춥니다.

## 테스트

| 테스트 | 내용 |
| --- | --- |
| `aec_sim_test` | 합성 음성 + 가상 방 응답으로 AEC 코어 검증: 단일 발화 ERLE, 더블토크 시 근단 음성 보존, 에코 경로 변화 후 재수렴, 지연 추정, 말이 끊길 때마다 에코 지연이 바뀌는 구간(지연 점프 추종), 참조 없을 때 투명성 |
| `fft_test`, `fft_test_scalar` | FFT(PFFFT, SIMD 경로와 스칼라 경로)를 4–32768점에서 배정밀도 DFT와 비교, 정방향·역방향 왕복, 정렬되지 않은 포인터, 복사·이동. `fft_test` 는 마이크로 벤치마크도 출력 |
| `voice_host_test` | 빌드된 AbleVoice VST3를 호스트처럼 로드 → 미리 듣기가 지연으로 보고되는지, 합성 목소리로 학습한 뒤 다른 목소리를 줄이는지, 배운 목소리가 상태(프로젝트)에 저장되어 새 인스턴스에서 바로 동작하는지, 끄기가 그대로 통과하는지 |
| `plugin_host_test` | 빌드된 VST3를 DAW처럼 로드 → 사이드체인 버스 활성화, 두 Latency 모드의 보고 지연과 실제 출력 정렬 일치, L≠R 스테레오 사이드체인에서 플러그인 경유 에코 제거 (스테레오 vs 모노 참조 비교), 사이드체인 없을 때 통과 동작, 프리셋(호스트 프로그램) 값 적용, MIDI CC 제어 |
| `tests/realistic/run_realistic.py` | 내 목소리(TTS) + 스피커 소리 6종(음악 3장르·백색잡음·말소리 2종) × 조건(스피커 1/2대, 왜곡, 큰 번짐, 약한 에코, 에코 없음, 에코 켜짐/꺼짐) 17개 시나리오를 가상 방에서 측정. CI(Linux)에서 `--check` 로 20개 회귀 기준치 검사. 자세한 내용: [[realistic-test]] |
| `tests/realistic/run_voicechat.py` | 통화 앱처럼 상대가 말했다 멈췄다 하고, 말이 다시 시작될 때 에코 지연이 바뀌는 상황 5개. CI(Linux)에서 `--check`. 자세한 내용: [[realistic-test#통화 앱 테스트 (`run_voicechat.py`)|통화 앱 테스트]] |
| `tests/realistic/run_voice.py` | AbleVoice: 내 목소리 + 다른 목소리(통화 잔여, 방 안 사람) 6개 시나리오에서 내 목소리 보존, 다른 목소리 감쇄, 사이드체인 학습 보호, 마이크가 바뀔 때 재학습(학습 켜짐) / 고정(학습 꺼짐). CI(Linux)에서 `--check --lookahead 100`. 자세한 내용: [[ablevoice#6. 테스트 결과 (시뮬레이션)|AbleVoice 테스트 결과]] |

Linux에서 측정한 결과 예시:

```
aec_sim_test      [LinearOnly] ERLE single-talk 23.3 dB, after path change 24.3 dB, double-talk SER -5.1 → 18.4 dB, delay 35.0 ms (true 35.0)
                  [Clean]      ERLE single-talk 38.1 dB, after path change 41.0 dB
plugin_host_test  latency Quality 1024 / Low 512 samples, ERLE stereo reference 64.1 dB vs mono sum 6.2 dB
realistic         after singing (linear / clean): pop 27.1 / 39.5, EDM 26.7 / 38.8, piano 17.5 / 21.4,
                  white noise 33.9 / 48.2, speech 25.3 / 31.9 dB; no echo: vocal untouched (46.3 → 46.3 dB)
```

CPU 사용량은 [[dsp-design#CPU (48 kHz, 마이크 채널당, 단일 코어)|DSP 설계]] 참고.

### CPU 벤치마크 (`--bench`)

`AbleAecHostTest` 는 빌드된 플러그인을 DAW처럼 작은 버퍼로 호출하면서 버퍼 하나에 걸린 시간을 잽니다. 평균이 낮아도 한 버퍼라도 버퍼 시간(96 샘플이면 2 ms)을 넘기면 소리가 끊기므로 99 % 지점과 최대값을 봅니다.

```bash
build/AbleAecHostTest_artefacts/Release/AbleAecHostTest \
  build/AbleAEC_artefacts/Release/VST3/AbleAEC.vst3 --bench \
  [--block 96] [--seconds 10] [--repeat 3] [--mono-mic] [--echo] [--latency quality|low] [--smooth] [--rt]
```

| 옵션 | 뜻 |
| --- | --- |
| `--block n` | 호스트 버퍼 크기 (기본 96 샘플) |
| `--mono-mic` / `--echo` | 기본은 L ≠ R 스테레오 잡음 마이크. 모노 마이크(L = R) / 에코가 들어간 마이크 |
| `--latency low` | 저지연 모드 |
| `--smooth` | CPU 분산 켜기 (실시간 속도로 호출) |
| `--rt` | 측정 스레드를 실시간 우선순위로 (DAW와 비슷하게) |

v0.1.1 → 현재 (48 kHz, 96 샘플 버퍼, 품질 우선, CPU 분산 꺼짐, 클라우드 Linux 4코어, 실행 3–6회 범위):

| 조건 | 평균 | 99 % 지점 | 최대 |
| --- | --- | --- | --- |
| 스테레오 마이크 | 12.4–14.2 % → **2.9–3.4 %** | 87–100 % → **6–9 %** | 131–255 % → **13–21 %** |
| 모노 마이크 | 6.1–6.5 % → **1.7–2.5 %** | 42–47 % → **7–9 %** | 52–135 % → **17–40 %** |
| 에코 입력 | 6.4–7.4 % → **1.5–1.6 %** | 62–71 % → **6 %** | 72–264 % → **10–13 %** |
| 저지연, 스테레오 마이크 | 26–27 % → **5.8–6.7 %** | 96–99 % → **10–12 %** | 213–280 % → **35–67 %** |

퍼센트는 버퍼 시간(2 ms) 대비입니다. 최대값은 같은 컴퓨터의 다른 작업 때문에 가끔 수 ms씩 튀므로(전후 모두), 99 % 지점이 더 믿을 만합니다. 32 샘플 버퍼에서도 99 % 지점은 버퍼 시간의 14–18 %입니다 (CPU 분산을 켜면 3–4 %).

### 오프라인 WAV 처리 도구

`aec_wav` 는 플러그인과 같은 알고리즘으로 WAV 파일을 처리합니다. 사용법은 [[realistic-test#내 녹음으로 확인하기 (`aec_wav`)|실환경 테스트 문서]] 참고.

## 관련 문서

- [[AbleAEC-MOC|문서 목차]]
- [[dsp-design|DSP 설계]]
- [[realistic-test|실환경 시뮬레이션 테스트]]
