#!/usr/bin/env python3

"""Analysis Engine human_policy 액션의 응답 계약, 일반 분석과의 일치, 검증 오류를 확인한다.

사용법:
  python3 cpp/tests/test_analysis_human_policy.py <katago> <config> <human-model> [--main-model <model>]

--main-model을 주면 주 모델 + 사람 모델(Hybrid) 엔진과 AI 전용 엔진 검사도 함께 실행한다.
"""

import argparse
import json
import queue
import re
import subprocess
import sys
import threading
import time


OVERRIDE = (
    "logFile=,logDir=,logTimeStamp=false,logAllRequests=false,"
    "logAllResponses=false,numAnalysisThreads=2,numSearchThreadsPerAnalysisThread=1,"
    "nnCacheSizePowerOfTwo=18,nnMutexPoolSizePowerOfTwo=12,nnMaxBatchSize=32,"
    "nnRandomize=false,forDeterministicTesting=true,warnUnusedFields=true"
)

PROFILES = ["rank_20k", "rank_5k", "rank_1d", "rank_9d", "preaz_3k", "proyear_2020"]

# 같은 색 연속 착수(B,B)와 pass를 포함한 수순이다.
MOVES = [
    ["B", "Q16"], ["W", "D4"], ["B", "Q4"], ["B", "D16"], ["W", "C14"],
    ["B", "pass"], ["W", "R3"], ["B", "R4"], ["W", "Q3"],
]


class Engine:
    """한 Analysis Engine 프로세스와 줄 단위 JSON으로 주고받는다."""

    def __init__(self, katago, config, model, human_model=None, extra_override=""):
        """엔진을 띄운다. 매개변수는 실행 파일, 설정, 주 모델, 선택 사람 모델, 추가 덮어쓰기다."""
        command = [katago, "analysis", "-config", config, "-model", model]
        if human_model is not None:
            command += ["-human-model", human_model]
        override = OVERRIDE + ("," + extra_override if extra_override else "")
        command += ["-override-config", override]
        self.process = subprocess.Popen(
            command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True, bufsize=1,
        )
        self.lines = queue.Queue()
        self.stderr_chunks = []
        threading.Thread(target=self._read_stdout, daemon=True).start()
        threading.Thread(target=self._read_stderr, daemon=True).start()

    def _read_stdout(self):
        """표준 출력의 JSON 줄을 큐에 넣는다. 반환값은 없다."""
        for line in self.process.stdout:
            self.lines.put(json.loads(line))
        self.lines.put(None)

    def _read_stderr(self):
        """표준 오류를 모은다. 반환값은 없다."""
        for line in self.process.stderr:
            self.stderr_chunks.append(line)

    def send(self, value):
        """요청 한 개를 보낸다. value는 JSON 객체다. 반환값은 없다."""
        self.process.stdin.write(json.dumps(value) + "\n")
        self.process.stdin.flush()

    def collect(self, predicate_done, timeout=300):
        """predicate_done(응답 목록)이 참이 될 때까지 응답을 모아 반환한다."""
        got = []
        deadline = time.time() + timeout
        while not predicate_done(got):
            remaining = deadline - time.time()
            assert remaining > 0, ("timeout", got[-5:], "".join(self.stderr_chunks)[-3000:])
            value = self.lines.get(timeout=remaining)
            assert value is not None, ("engine exited", "".join(self.stderr_chunks)[-3000:])
            got.append(value)
        return got

    def query(self, value, expected, timeout=300):
        """요청을 보내고 같은 id의 응답 expected개(경고 제외)를 반환한다."""
        self.send(value)
        got = self.collect(lambda g: len([v for v in g if v.get("id") == value["id"] and "warning" not in v]) >= expected,
                           timeout)
        return [v for v in got if v.get("id") == value["id"] and "warning" not in v], got

    def close(self):
        """표준 입력을 닫고 정상 종료를 기다린다. 반환값은 표준 오류 전문이다."""
        self.process.stdin.close()
        self.process.wait(timeout=300)
        time.sleep(0.2)
        assert self.process.returncode == 0, "".join(self.stderr_chunks)[-3000:]
        return "".join(self.stderr_chunks)


def nn_rows(stderr_text):
    """정상 종료 로그의 모델별 'NN rows' 값을 순서대로 반환한다."""
    return [int(v) for v in re.findall(r"NN rows: (\d+)", stderr_text)]


def position(request_id, moves=MOVES, turns=None, x=19, y=19, **options):
    """검증용 국면 공통 필드를 만든다."""
    value = {"id": request_id, "boardXSize": x, "boardYSize": y, "rules": "korean", "komi": 6.5,
             "moves": moves, "analyzeTurns": turns if turns is not None else list(range(len(moves) + 1))}
    value.update(options)
    return value


def human_policy_query(request_id, profiles, **options):
    """human_policy 요청을 만든다."""
    return position(request_id, action="human_policy", humanSLProfiles=profiles, **options)


def analysis_query(request_id, profile, ignore_pre_root=False, **options):
    """같은 국면의 일반 분석(방문 1회, 정책 포함) 요청을 만든다."""
    return position(request_id, maxVisits=1, includePolicy=True,
                    overrideSettings={"humanSLProfile": profile, "ignorePreRootHistory": ignore_pre_root},
                    **options)


def by_turn(responses):
    """응답을 turnNumber로 묶는다."""
    result = {}
    for value in responses:
        assert value["turnNumber"] not in result, value
        result[value["turnNumber"]] = value
    return result


def expected_next_players(moves, initial_player=None):
    """엔진 규칙(수순의 색이 다르면 그 색으로 바꿈)대로 턴별 둘 차례를 계산한다."""
    players = []
    next_player = initial_player or (moves[0][0] if moves else "B")
    for color, _ in moves:
        players.append(next_player)
        next_player = "W" if color == "B" else "B"
    players.append(next_player)
    return players


def check_shape(response, profiles, x, y, next_player):
    """human_policy 응답의 필드, 길이, 확률 합을 검사한다."""
    assert set(response) == {"id", "action", "turnNumber", "isDuringSearch", "nextPlayer",
                             "humanSLProfiles", "humanPolicies"}, response
    assert response["action"] == "human_policy" and response["isDuringSearch"] is False
    assert response["humanSLProfiles"] == profiles
    assert response["nextPlayer"] == next_player, (response["turnNumber"], response["nextPlayer"], next_player)
    assert len(response["humanPolicies"]) == len(profiles)
    for policy in response["humanPolicies"]:
        assert len(policy) == x * y + 1
        legal = [p for p in policy if p != -1]
        assert all(p >= 0 for p in legal)
        assert abs(sum(legal) - 1.0) < 1e-3, sum(legal)


def compare_with_analysis(engine, key, label, moves=MOVES, ignore_pre_root=False, **pos_options):
    """일반 분석 결과를 먼저 받고 캐시를 비운 뒤 human_policy와 값이 정확히 같은지 확인한다."""
    turns = list(range(len(moves) + 1))
    expected = {}
    for index, profile in enumerate(PROFILES):
        responses, _ = engine.query(analysis_query(f"{label}-a{index}", profile, ignore_pre_root,
                                                   moves=moves, turns=turns, **pos_options), len(turns))
        for turn, value in by_turn(responses).items():
            assert key in value, value
            expected[(turn, profile)] = value[key]
    engine.query({"id": f"{label}-clear", "action": "clear_cache"}, 1)
    responses, _ = engine.query(human_policy_query(
        f"{label}-hp", PROFILES, moves=moves, turns=turns,
        overrideSettings={"ignorePreRootHistory": ignore_pre_root}, **pos_options), len(turns))
    initial = pos_options.get("initialPlayer")
    players = expected_next_players(moves, initial.upper() if initial else None)
    mismatches = 0
    for turn, value in by_turn(responses).items():
        check_shape(value, PROFILES, 19, 19, players[turn])
        for index, profile in enumerate(PROFILES):
            if value["humanPolicies"][index] != expected[(turn, profile)]:
                mismatches += 1
    assert mismatches == 0, f"{label}: {mismatches} (turn, profile) pairs differ from normal analysis {key}"
    print(f"ok {label}: {len(turns)} turns x {len(PROFILES)} profiles equal normal analysis {key}")


def test_human_as_main(args):
    """사람 모델을 주 모델로 쓴 엔진에서 policy 일치, 모양, 오류, 종료를 검사한다."""
    engine = Engine(args.katago, args.config, args.human_model)
    # (1)(4) 일반 분석 policy와 정확히 일치. 같은 색 연속 착수, initialPlayer, ignorePreRootHistory 포함.
    compare_with_analysis(engine, "policy", "main-history")
    compare_with_analysis(engine, "policy", "main-ignore-pre-root", ignore_pre_root=True)
    compare_with_analysis(engine, "policy", "main-initial-player", moves=MOVES[:4], initialPlayer="W")

    # (4) 수가 없는 국면과 initialPlayer
    responses, _ = engine.query(human_policy_query("empty-w", ["rank_1d"], moves=[], turns=[0], initialPlayer="W"), 1)
    check_shape(responses[0], ["rank_1d"], 19, 19, "W")
    print("ok initialPlayer without moves")

    # 분석 엔진 기본값(ignorePreRootHistory=true)도 일반 분석과 같아야 한다. 덮어쓰기 없이 비교한다.
    hp, _ = engine.query(human_policy_query("default-hist", ["rank_2d"], turns=[3]), 1)
    an, _ = engine.query(position("default-hist-a", turns=[3], maxVisits=1, includePolicy=True,
                                  overrideSettings={"humanSLProfile": "rank_2d"}), 1)
    assert hp[0]["humanPolicies"][0] == an[0]["policy"]
    print("ok default ignorePreRootHistory equals normal analysis")

    # (5) 마지막이 pass, 놓인 자리는 -1
    responses, _ = engine.query(human_policy_query("illegal", ["rank_9d"], turns=[len(MOVES)]), 1)
    policy = responses[0]["humanPolicies"][0]
    occupied = 0
    for color, point in MOVES:
        if point == "pass":
            continue
        x = ord(point[0]) - ord("A") - (1 if point[0] > "I" else 0)
        y = 19 - int(point[1:])
        assert policy[y * 19 + x] == -1, (point, policy[y * 19 + x])
        occupied += 1
    assert policy.count(-1) == occupied, policy.count(-1)
    assert policy[-1] >= 0
    print(f"ok occupied points -1 ({occupied}), pass entry {policy[-1]}")

    # (7) 직사각형 판
    rect_moves = [["B", "C3"], ["W", "G10"]]
    responses, _ = engine.query(human_policy_query("rect", ["rank_5k", "rank_3d"], moves=rect_moves,
                                                   x=9, y=13, turns=[0, 1, 2],
                                                   overrideSettings={"ignorePreRootHistory": False}), 3)
    for value in responses:
        check_shape(value, ["rank_5k", "rank_3d"], 9, 13, expected_next_players(rect_moves)[value["turnNumber"]])
    analysis, _ = engine.query(analysis_query("rect-a", "rank_3d", moves=rect_moves, x=9, y=13, turns=[2]), 1)
    assert by_turn(responses)[2]["humanPolicies"][1] == analysis[0]["policy"]
    print("ok rectangular 9x13 board (length 118, equals analysis policy)")

    # (3) 검증 오류. 각 오류 뒤에도 프로세스가 살아 있어야 한다.
    bad_cases = [
        ("missing", None),
        ("not-array", "rank_1d"),
        ("empty-list", []),
        ("too-many", [f"rank_{(i % 29) + 1}k" if i < 20 else f"rank_{(i % 9) + 1}d" for i in range(65)]),
        ("unknown", ["rank_1d", "rank_99k"]),
        ("empty-name", [""]),
        ("underscore", ["_"]),
        ("non-string", [5]),
        ("duplicate", ["rank_1d", "rank_1d"]),
    ]
    for label, profiles in bad_cases:
        value = position(f"bad-{label}", action="human_policy", turns=[0])
        if profiles is not None:
            value["humanSLProfiles"] = profiles
        responses, _ = engine.query(value, 1)
        assert responses[0].get("field") == "humanSLProfiles" and "error" in responses[0], responses
        print(f"ok error {label}: {responses[0]['error']}")
    # 64개는 허용한다(29급수 + 9단 등 서로 다른 이름 64개).
    names = [f"rank_{k}k" for k in range(1, 21)] + [f"rank_{d}d" for d in range(1, 10)]
    names += [f"preaz_{k}k" for k in range(1, 21)] + [f"preaz_{d}d" for d in range(1, 10)]
    names += [f"proyear_{year}" for year in range(2016, 2022)]
    assert len(names) == 64 and len(set(names)) == 64
    responses, _ = engine.query(human_policy_query("max64", names, turns=[1]), 1)
    check_shape(responses[0], names, 19, 19, "W")
    print("ok 64 profiles accepted after errors (process alive)")

    # 다른 액션에 붙은 humanSLProfiles는 경고 후 무시한다.
    _, all_lines = engine.query(analysis_query("stray", "rank_1d", turns=[0], humanSLProfiles=["rank_1d"]), 1)
    assert any(v.get("id") == "stray" and v.get("field") == "humanSLProfiles" and "warning" in v for v in all_lines)
    print("ok humanSLProfiles on normal analysis gives warning")

    # (6) 평가 전 종료 요청은 noResults
    # 흑만 돌을 놓고 백은 pass해서 따냄이 없는 긴 수순을 만든다.
    long_moves = []
    for i in range(60):
        long_moves += [["B", f"{'ABCDEFGHJKLMNOPQRST'[i % 19]}{(i // 19) + 1}"], ["W", "pass"]]
    turns = list(range(len(long_moves) + 1))
    engine.send(human_policy_query("term", names, moves=long_moves, turns=turns))
    engine.send({"id": "term-ack", "action": "terminate", "terminateId": "term"})
    got = engine.collect(lambda g: len([v for v in g if v.get("id") == "term"]) >= len(turns)
                         and any(v.get("id") == "term-ack" for v in g))
    term = by_turn([v for v in got if v.get("id") == "term"])
    assert sorted(term) == turns
    no_results = [t for t, v in term.items() if v.get("noResults")]
    for turn, value in term.items():
        if not value.get("noResults"):
            check_shape(value, names, 19, 19, expected_next_players(long_moves)[turn])
        else:
            assert set(value) == {"id", "turnNumber", "isDuringSearch", "noResults"}, value
    assert len(no_results) > 0, "no turn was terminated before evaluation"
    print(f"ok terminate: {len(no_results)}/{len(turns)} turns answered noResults, rest normal")

    # priority: 높은 우선순위 요청이 먼저 처리되는지는 보장 범위가 아니므로 응답 수만 확인한다.
    responses, _ = engine.query(human_policy_query("prio", ["rank_1d"], turns=[0, 1], priority=5), 2)
    assert sorted(v["turnNumber"] for v in responses) == [0, 1]
    print("ok priority accepted")
    engine.close()


def test_cache_sharing(args):
    """두 경로가 같은 캐시 항목을 쓰는지 신경망 행 수로 확인한다."""
    turns = list(range(len(MOVES) + 1))
    profiles = PROFILES[:3]
    expected_rows = len(turns) * len(profiles)
    for order in ("human_policy_first", "analysis_first"):
        engine = Engine(args.katago, args.config, args.human_model)
        steps = ["hp", "an"] if order == "human_policy_first" else ["an", "hp"]
        for step in steps:
            if step == "hp":
                engine.query(human_policy_query(f"{order}-hp", profiles, turns=turns,
                                                overrideSettings={"ignorePreRootHistory": False}), len(turns))
            else:
                for index, profile in enumerate(profiles):
                    engine.query(analysis_query(f"{order}-a{index}", profile, turns=turns), len(turns))
        rows = nn_rows(engine.close())
        assert rows == [expected_rows], (order, rows, expected_rows)
        print(f"ok cache sharing ({order}): NN rows {rows[0]} == turns x profiles {expected_rows}")


def test_hybrid(args):
    """주 모델 + 사람 모델 엔진에서 일반 분석 humanPolicy와 일치하는지 검사한다."""
    engine = Engine(args.katago, args.config, args.main_model, args.human_model)
    compare_with_analysis(engine, "humanPolicy", "hybrid-history")
    compare_with_analysis(engine, "humanPolicy", "hybrid-ignore-pre-root", ignore_pre_root=True)
    engine.close()


def test_ai_only(args):
    """사람 모델이 없는 엔진은 action 필드 오류를 내고 계속 동작해야 한다."""
    engine = Engine(args.katago, args.config, args.main_model)
    responses, _ = engine.query(human_policy_query("ai", ["rank_1d"], turns=[0]), 1)
    assert responses[0].get("field") == "action" and "error" in responses[0], responses
    print(f"ok AI-only engine: {responses[0]['error']}")
    responses, _ = engine.query(position("ai-normal", turns=[0], maxVisits=1), 1)
    assert "moveInfos" in responses[0], responses
    print("ok AI-only engine still answers normal analysis")
    engine.close()


def main():
    """명령행 인자를 해석해 검사를 실행한다."""
    parser = argparse.ArgumentParser()
    parser.add_argument("katago")
    parser.add_argument("config")
    parser.add_argument("human_model")
    parser.add_argument("--main-model")
    args = parser.parse_args()
    test_human_as_main(args)
    test_cache_sharing(args)
    if args.main_model:
        test_hybrid(args)
        test_ai_only(args)
    print("all human_policy tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
