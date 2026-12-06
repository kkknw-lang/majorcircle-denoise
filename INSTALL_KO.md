# MajorCircle Denoise v3.0 설치 및 사용 방법 (Logic Pro)

## 설치 (터미널에 한 번에 붙여넣기)
1. 다운로드한 `MajorCircle-Denoise-mac.zip`을 더블클릭해서 압축을 푸세요.
2. **터미널** 앱을 열고 아래 내용을 통째로 붙여넣은 뒤 Enter를 누르세요. 이전 버전이 있으면 새 버전으로 바뀌어요.

```
f=$(find ~/Downloads ~/Desktop -maxdepth 4 -name "MajorCircle Denoise.component" -print0 2>/dev/null | xargs -0 ls -dt 2>/dev/null | head -1); if [ -z "$f" ]; then echo "파일을 못 찾았어요"; else mkdir -p ~/Library/Audio/Plug-Ins/Components && rm -rf ~/Library/Audio/Plug-Ins/Components/"MajorCircle Denoise.component" && cp -R "$f" ~/Library/Audio/Plug-Ins/Components/ && xattr -dr com.apple.quarantine ~/Library/Audio/Plug-Ins/Components/"MajorCircle Denoise.component" && echo "설치 완료"; fi
```

3. Logic Pro를 완전히 껐다가 다시 켜고, **Audio FX → Audio Units → majorcircle → MajorCircle Denoise**를 고르세요.

> 이전 버전(v1, v2)을 넣어둔 Logic 프로젝트는 음역대 설정이 기본값(100%)으로 돌아가요. 음역대 개수가 바뀌었기 때문이에요.

## 화면 보는 법
- **회색 영역 (Input)**: 들어오는 소리
- **주황 점선 (Noise threshold)**: 플러그인이 "이 아래는 노이즈"라고 판단하는 선
- **보라색 선 (Output)**: 노이즈를 줄인 뒤의 소리
- **청록색 선과 점 (Band reduction)**: 음역대별로 얼마나 줄일지. 점을 **위아래로 끌면** 바로 바뀌고, **더블클릭**하면 100%로 돌아가요.

## 조절 항목
| 이름 | 하는 일 | 팁 |
|---|---|---|
| **THRESHOLD** | 노이즈로 볼 기준의 높이 (dB) | 올리면 더 많이 지우고, 내리면 소리를 더 보존해요. 기본값은 3 dB예요. |
| **REDUCTION** | 노이즈를 최대 얼마나 줄일지 (dB) | 기본값 30 dB. 음악이 답답해지면 20 dB 정도로 내리세요. |
| **SMOOTHING** | 처리의 부드러움 | 삐릭거리는 잔여음(뮤지컬 노이즈)이 들리면 올리세요. |
| **BAND REDUCTION** (40Hz ~ 16kHz, 10개) | 음역대마다 REDUCTION을 몇 % 적용할지 | 히스(쉬~)는 5k·8k·12k·16k에 몰려 있어요. 이 대역은 100%로 두고, 고음이 깎여 들리는 대역만 낮추세요. |
| **Listen to removed noise** | 지워지는 소리만 들려줘요 | 목소리가 섞여 들리면 THRESHOLD를 내리거나 해당 음역대를 낮추세요. |

## 노이즈 학습 (LEARN): 가장 강력한 방법
1. 노래나 말소리 없이 **노이즈만 있는 구간**을 재생하세요. 곡 앞부분 1~2초면 충분해요.
2. 재생 중에 **LEARN** 버튼을 누르면 빨간색으로 바뀌면서 학습을 시작해요.
3. 1초 이상 지난 뒤 **LEARN**을 다시 누르면 학습이 끝나요. 모드가 자동으로 **Learned**로 바뀌어요.
4. 학습한 노이즈는 **Logic 프로젝트에 함께 저장**돼요.

- **Auto 모드**: 재생을 시작하는 **첫 순간부터** 노이즈를 추정해서 바로 줄여요. 곡 중간부터 재생해도 마찬가지예요. 이후에도 노이즈 바닥을 계속 따라가요.
- **Learned 모드**: 학습한 노이즈를 기준으로 지워요. 노이즈가 일정하다면 Auto보다 정확해요.

## 완성된 곡의 히스(쉬~) 지우기 추천 순서
1. 기본값 그대로 걸고 들어보세요. 대부분 이것만으로 충분해요.
2. 쉬~ 소리가 아직 남으면 **THRESHOLD**를 6 dB 정도까지 올리세요.
3. 심벌이나 고음이 깎여 들리면 **REDUCTION**을 20 dB로 내리거나, 12k·16k 점을 조금 내리세요.
4. **Listen to removed noise**를 켜서 쉬~ 소리만 들리면 잘 된 거예요. 악기 소리가 많이 섞여 들리면 THRESHOLD를 내리세요.

## 알아두면 좋은 점
- 음악 소리가 큰 부분은 그 소리가 히스를 가려주기 때문에 덜 깎고, 조용한 부분과 히스만 있는 곳은 강하게 깎아요. 그래서 음악은 살리고 쉬~ 소리만 줄어들어요.
- 지연(레이턴시)이 2048샘플(48kHz 기준 약 43ms)이에요. Logic이 자동으로 보정해줘요.
- 스테레오 트랙은 좌우를 같은 양만큼 줄여서 소리의 위치(스테레오 이미지)가 흔들리지 않아요.
- VST3 버전(`.vst3`)은 Logic에서는 쓰지 않아요. 다른 프로그램에서 쓰려면 `~/Library/Audio/Plug-Ins/VST3` 폴더에 넣으세요.
