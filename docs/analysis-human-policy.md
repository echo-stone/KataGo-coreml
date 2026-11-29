# Analysis Engine `human_policy` 액션 계약

`action: "human_policy"`는 탐색 없이 요청한 턴마다 여러 humanSL 프로필의 사람 모델
정책값을 계산한다. 한 국면의 프로필 행은 신경망 평가기에 함께 넣으므로 같은
GPU 배치에 모일 수 있다. 같은 국면·프로필의 값은 일반 분석의 `humanPolicy`
(Hybrid 엔진) 또는 `policy`(사람 모델을 주 모델로 쓴 엔진)와 같다.

## 요청

위치·규칙·덤·`analyzeTurns`·`priority`·`priorities`·`overrideSettings`는 일반
분석 요청과 같게 해석한다. `analyzeTurns`를 생략하면 마지막 착수 후 한 턴을
평가한다. 턴마다 별도 요청으로 대기열에 들어가므로 `priority` 순서와
`terminate`/`terminate_all`이 일반 분석과 같이 적용된다.

```json
{"id":"q1","action":"human_policy","boardXSize":19,"boardYSize":19,"rules":"korean","komi":6.5,
 "moves":[["B","Q16"],["W","D4"]],"analyzeTurns":[0,1],
 "humanSLProfiles":["rank_20k","rank_9d"],
 "overrideSettings":{"ignorePreRootHistory":false},"priority":0}
```

| 필드 | 설명 |
| --- | --- |
| `humanSLProfiles` | 필수. 서로 다른 프로필 이름 문자열 1개 이상 64개 이하. 이름 규칙은 `overrideSettings.humanSLProfile`과 같다(`rank_20k`~`rank_9d`, `preaz_*`, `rank_<흑>_<백>`, `proyear_<연도>`) |
| `overrideSettings` | 일반 분석과 같다. 결과에 영향을 주는 값은 `ignorePreRootHistory`, `ignoreAllHistory`, `conservativePass`, `enablePassingHacks`, `nnPolicyTemperature`, `drawEquivalentWinsForWhite`, `avoidMYTDaggerHackPla`, `playoutDoublingAdvantage(Pla)`, 판정 모드(`alwaysComputePassAliveUnderSuicideRules`, `excludeTerritoryAdjacentToAtari`)다. `humanSLProfile`은 쓰지 않는다 |
| `maxVisits`, `includePolicy` 등 | 받아들이지만 쓰지 않는다 |

분석 엔진의 `ignorePreRootHistory` 기본값은 `true`다. 이전 수순을 입력에 넣으려면
`overrideSettings.ignorePreRootHistory=false`를 보낸다. 일반 분석과 값을 비교할
때는 두 요청의 이 값을 같게 맞춘다.

## 응답

분석한 턴마다 한 줄을 쓴다.

```json
{"id":"q1","action":"human_policy","turnNumber":0,"isDuringSearch":false,
 "nextPlayer":"B","humanSLProfiles":["rank_20k","rank_9d"],
 "humanPolicies":[[0.0012, 0.0031, -1, 0.0004],[0.0008, 0.0029, -1, 0.0002]]}
```

| 필드 | 설명 |
| --- | --- |
| `action` | 항상 `human_policy` |
| `turnNumber` | 평가한 턴 |
| `isDuringSearch` | 항상 `false` |
| `nextPlayer` | 그 턴에 둘 차례 `B` 또는 `W`. 일반 분석이 루트로 쓰는 값과 같다(같은 색 연속 착수와 `initialPlayer` 규칙 포함) |
| `humanSLProfiles` | 요청 순서 그대로의 프로필 이름 |
| `humanPolicies` | `humanSLProfiles[i]`의 정책값 배열이 `humanPolicies[i]`다. 길이 `boardXSize*boardYSize+1`, 왼쪽 위부터 행 우선, 마지막이 pass, 둘 수 없는 자리는 `-1`, 유효숫자 8자리 반올림(`Global::roundDynamic(p, 8)`). 일반 분석의 `policy`/`humanPolicy`와 같은 형식이다 |

평가 전에 `terminate`/`terminate_all`로 종료되면 그 턴은 일반 분석과 같은
`{"id","turnNumber","isDuringSearch":false,"noResults":true}`를 받는다.

## 검증 오류

오류는 요청을 해석할 때 필드 오류로 돌려주고, 그 요청은 대기열에 넣지 않는다.
초기화되지 않은 프로필이 평가기에 들어가면 `Global::fatalError`로 엔진 프로세스가
종료되므로 모든 이름을 이 단계에서 검사한다.

| 조건 | `field` | `error` |
| --- | --- | --- |
| 메타 입력 모델이 없는 엔진(AI 전용) | `action` | `human_policy requires a human SL model that uses humanSLProfile (pass -human-model, or a main model that uses humanSLProfile)` |
| `humanSLProfiles`가 없거나 배열이 아니거나 비었거나 64개 초과, 또는 문자열이 아닌 원소 | `humanSLProfiles` | `Must be an array of 1 to 64 humanSL profile name strings` |
| 알 수 없는 이름 | `humanSLProfiles` | `Unknown human SL network profile: <이름>` |
| 빈 이름(`""`, `"_"`) | `humanSLProfiles` | `Profile name must not be empty: "<이름>"` |
| 중복 이름 | `humanSLProfiles` | `Duplicate humanSL profile: <이름>` |

`action` 오류를 먼저 검사하고, 프로필은 앞에서부터 검사해 첫 오류 하나만 보낸다.
다른 종류의 요청에 `humanSLProfiles`를 붙이면 `field: "humanSLProfiles"` 경고
`Only used by action human_policy, ignoring`을 보내고 무시한다. 알 수 없는 액션
오류 문구 끝에는 `or 'human_policy'`가 추가되었다.

## 일반 분석과의 관계

평가기 선택은 다음 순서다.

1. 메타 입력을 받는 `-human-model` 평가기가 있으면 그것을 쓴다(Hybrid 엔진).
2. 없고 주 모델이 메타 입력을 받으면 주 모델을 쓴다(사람 모델을 주 모델로 쓴 엔진).
3. 둘 다 아니면 `action` 필드 오류다.

입력 매개변수는 일반 분석 루트 평가(`Search::initNodeNNOutput`의 `isRoot=true`
분기)와 같다. `drawEquivalentWinsForWhite`, `conservativePassAndIsRoot`,
`enablePassingHacks`, `nnPolicyTemperature`, `avoidMYTDaggerHack`,
`rootPolicyOptimism`(메타 모델은 평가기에서 0으로 바뀐다),
`playoutDoublingAdvantage` 부호, `ignorePreRootHistory`/`ignoreAllHistory`일 때
`maxHistory=0`, 대칭 미지정을 그대로 쓴다. Hybrid 엔진에서는
`Search::paramsForHumanEvaluator`와 같이 사람 평가기 기준의 판정 모드 덮어쓰기를
적용한다. 기록(`BoardHistory`) 모드는 일반 분석과 같이 주 평가기 기준으로 정한다.

캐시는 쓰고(`skipCache=false`) 소유권 맵을 포함해 요청한다(`includeOwnerMap=true`).
일반 분석의 루트 평가도 소유권 맵을 포함해 저장한다. 소유권 맵이 없는 캐시
항목은 소유권 맵이 필요한 다음 루트 평가에서 신경망을 다시 돌리게 하므로, 같은
조건으로 저장해 두 경로가 항목을 그대로 공유하게 했다. Metal/CoreML 백엔드는
소유권 출력을 항상 계산하고 결과 복사만 생략하므로 추가 비용은 행마다 `x*y`개
실수의 복사와 캐시 메모리다. 소유권 맵이 있는 항목은 소유권을 요구하지 않는
요청도 만족한다.

## 구현

| 파일 | 변경 |
| --- | --- |
| `cpp/command/analysis.cpp` | `AnalyzeRequestKind::HUMAN_POLICY`, 액션 해석과 검증, 허용 키 `humanSLProfiles`, 턴별 요청 복사, `reportHumanPolicy`, 분석 루프 분기 |
| `cpp/neuralnet/nneval.h`, `nneval.cpp` | 기존 `evaluate`를 `evaluateBegin`(해시·캐시 조회·입력 채우기)과 `evaluateEnd`(대기·후처리·캐시 저장)로 나누고, `evaluate`는 둘 사이에 한 행을 넣는다. `evaluateMany`는 행마다 `evaluateBegin`을 한 뒤 캐시에 없는 행을 `forcePushMany`로 한 번에 넣고 행마다 `evaluateEnd`를 한다 |
| `cpp/core/threadsafequeue.h` | `forcePushMany`. 잠금 한 번으로 모두 넣고 대기열이 비어 있었으면 알린다 |

## 한계

| 항목 | 내용 |
| --- | --- |
| 배치 보장 | 한 국면의 행이 같은 배치에 들어가는 것은 대기열이 비어 있고 행 수가 `nnMaxBatchSize` 이하일 때다. 다른 요청과 섞이면 나뉠 수 있다. 결과는 같고 처리량만 달라진다 |
| 수치 차이 | FP16 연산은 배치 크기에 따라 값이 미세하게 달라질 수 있다. 로컬 CoreML/ANE 검증에서는 캐시를 비운 뒤 다시 계산해도 일반 분석과 값이 정확히 같았다 |
| 대칭 | 일반 분석과 같이 엔진이 고른 대칭 하나로 평가한다. `nnRandomize=true`이면 배치마다 대칭이 무작위라 캐시를 공유하지 않은 두 실행의 값은 다를 수 있다. 여러 대칭의 평균(`rootNumSymmetriesToSample`)은 지원하지 않는다 |
| 종료 | 평가를 기다리는 동안에는 종료 요청으로 중단되지 않는다. 평가가 끝난 뒤 결과를 버리고 `noResults`를 보낸다 |
| antiMirror | 일반 분석은 `antiMirror` 조건에서 주 평가기 정책을 탐색 단계에서 보정한다. 이 액션은 보정하지 않은 신경망 정책을 돌려준다 |

## 테스트

`cpp/tests/test_analysis_human_policy.py`는 다음을 검사한다.

- 사람 모델을 주 모델로 쓴 엔진: 여러 턴·6개 프로필에서 일반 분석(`maxVisits=1`,
  `includePolicy`) `policy`와 정확히 같음(이전 수순 포함·제외, `initialPlayer`, 같은
  색 연속 착수, pass 포함 수순, 엔진 기본 `ignorePreRootHistory`). 일반 분석 뒤
  `clear_cache`로 캐시를 비우고 다시 계산해 비교한다
- 응답 모양, `nextPlayer`, 놓인 자리 `-1`, 마지막 pass, 9x13 판 길이 118
- 검증 오류 9종 뒤에도 프로세스가 살아 있고 64개 프로필 요청이 처리됨
- 다른 요청의 `humanSLProfiles` 경고, `priority` 수용
- 평가 전 `terminate`가 `noResults`를 돌려줌
- 캐시 공유: 어느 경로를 먼저 실행해도 신경망 행 수가 `턴 수 × 프로필 수`
- `--main-model`을 주면 Hybrid 엔진의 `humanPolicy` 일치와 AI 전용 엔진의 `action` 오류

```sh
python3 cpp/tests/test_analysis_human_policy.py \
  cpp/build-coreml/katago <analysis 설정> "$HOME/.katago/human.bin.gz" \
  --main-model "$HOME/.katago/model.bin.gz"
```

스크립트는 `nnRandomize=false`, `numAnalysisThreads=2`, 로그 파일 없음으로 덮어써
실행한다. 저장소에는 사람 모델이 없으므로 사람 모델 파일이 있는 환경에서만
실행할 수 있다.

## 로컬 측정 (macOS, 참고용)

사람 모델을 주 모델로 쓴 엔진에서 200수 기보(rank_9d 정책 최댓값으로 생성) 201턴 ×
29프로필(rank_20k~rank_9d) = 5829행을 평가했다. A는 프로필마다 일반 분석 쿼리
(`maxVisits=1`, `includePolicy`)를 한 번에 보낸 방식, B는 `human_policy` 쿼리 하나다.
실행마다 새 프로세스를 띄워 캐시를 공유하지 않았다. 설정은 `analysis.coreml.cfg`
(신경망 서버 스레드 3개, `numSearchThreadsPerAnalysisThread=32`)를 따랐다. 아래는
안정된 반복 측정값이고, 같은 장비에서 다른 엔진 프로세스가 돌던 첫 측정은 1.5~2배
느려 제외했다. 운영 서버(RTX 4090, TensorRT)의 값이 아니다.

| 경로 | numAnalysisThreads / nnMaxBatchSize | A 초 (평가/초, 평균 배치) | B 초 (평가/초, 평균 배치) |
| --- | --- | --- | --- |
| CoreML/ANE (장치 100) | 4 / 64 | 17.5 (333, 1.0) | 18.7 (312, 29.1) |
| CoreML/ANE | 2 / 64 | 17.5 (333, 1.0) | 18.8 (310, 29.0) |
| CoreML/ANE | 16 / 64 | 18.6 (314, 4.0) | 18.8 (310, 63.4) |
| CoreML/ANE | 4 / 32 | 17.5 (333, 1.0) | 18.8 (310, 29.0) |
| Metal GPU/MPSGraph (장치 0) | 4 / 64 | 16.5 (353, 1.0) | 11.8 (492, 29.4) |
| Metal GPU | 4 / 32 | 18.4 (316, 1.0) | 12.6 (462, 29.0) |
| Metal GPU | 16 / 64 | 18.3 (319, 2.3) | 12.1 (480, 63.4) |
| Metal GPU | 2 / 64 | 22.8 (256, 1.1) | 14.1 (414, 29.0) |

B는 두 경로 모두 한 국면의 29행을 한 배치로 모았다(배치 수 약 200). CoreML 경로는
배치 안의 행을 행마다 따로 예측하므로(`metalbackend.swift`의 `concurrentPerform`)
배치를 모아도 빨라지지 않는다. MPSGraph 경로는 배치를 한 번에 계산하므로 B가
약 1.4~1.6배 빠르다.
