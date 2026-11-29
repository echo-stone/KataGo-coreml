#include "../core/global.h"
#include "../core/config_parser.h"
#include "../core/timer.h"
#include "../core/datetime.h"
#include "../core/makedir.h"
#include "../search/asyncbot.h"
#include "../search/patternbonustable.h"
#include "../program/setup.h"
#include "../program/playutils.h"
#include "../program/play.h"
#include "../pattern/detector.h"
#include "../command/commandline.h"
#include "../core/test.h"
#include "../main.h"

#include "../external/nlohmann_json/json.hpp"

#include <algorithm>

using namespace std;
using json = nlohmann::json;

// 목적: 승자와 백 기준 점수 차이를 GTP final_score 형식으로 변환한다.
// 매개변수: winner는 승자 또는 무승부를 뜻하는 C_EMPTY이고, finalWhiteMinusBlackScore는 백 점수에서 흑 점수를 뺀 값이다.
// 반환값: 무승부는 "0", 흑 승리는 "B+N.N", 백 승리는 "W+N.N" 형식의 문자열이다.
static string formatFinalScore(Player winner, double finalWhiteMinusBlackScore) {
  if(winner == C_EMPTY)
    return "0";
  else if(winner == P_BLACK)
    return "B+" + Global::strprintf("%.1f",-finalWhiteMinusBlackScore);
  else if(winner == P_WHITE)
    return "W+" + Global::strprintf("%.1f",finalWhiteMinusBlackScore);
  else
    ASSERT_UNREACHABLE;
}

enum class AnalyzeRequestKind {
  ANALYSIS,
  FINAL_SCORE,
  ALIVE,
  SHOWBOARD,
  HUMAN_POLICY,
};

// human_policy 요청 한 개에 담을 수 있는 최대 프로필 수다.
static constexpr size_t HUMAN_POLICY_MAX_PROFILES = 64;

// 목적: human_policy 평가의 신경망 입력 매개변수를 일반 분석의 루트 평가와 같게 만든다.
//       Search::initNodeNNOutput(isRoot=true)와 Search::paramsForHumanEvaluator를 그대로 따른다.
// 매개변수: params는 요청의 검색 설정, nextPla는 둘 차례, separateHumanEval은 별도 사람 평가기를 쓸 때 그 평가기
//           (주 평가기를 쓰면 NULL)이다.
// 반환값: 평가기에 넘길 MiscNNInputParams다. 대칭은 지정하지 않는다.
static MiscNNInputParams makeHumanPolicyNNInputParams(
  const SearchParams& params, Player nextPla, const NNEvaluator* separateHumanEval
) {
  MiscNNInputParams nnInputParams;
  nnInputParams.drawEquivalentWinsForWhite = params.drawEquivalentWinsForWhite;
  nnInputParams.conservativePassAndIsRoot = params.conservativePass;
  nnInputParams.enablePassingHacks = params.enablePassingHacks;
  nnInputParams.nnPolicyTemperature = params.nnPolicyTemperature;
  nnInputParams.avoidMYTDaggerHack = params.avoidMYTDaggerHackPla == nextPla;
  nnInputParams.policyOptimism = params.rootPolicyOptimism;
  if(params.playoutDoublingAdvantage != 0) {
    // 분석 검색은 루트 플레이어를 위한 검색이므로 지정이 없으면 둘 차례가 기준이다.
    Player playoutDoublingAdvantagePla = params.playoutDoublingAdvantagePla == C_EMPTY ? nextPla : params.playoutDoublingAdvantagePla;
    nnInputParams.playoutDoublingAdvantage = (
      getOpp(nextPla) == playoutDoublingAdvantagePla ? -params.playoutDoublingAdvantage : params.playoutDoublingAdvantage
    );
  }
  if(params.ignorePreRootHistory || params.ignoreAllHistory)
    nnInputParams.maxHistory = 0;
  if(separateHumanEval != NULL) {
    nnInputParams.passAliveSuicideRulesOverride =
      Search::resolveAlwaysComputePassAliveUnderSuicideRules(params, separateHumanEval) ? 1 : 0;
    nnInputParams.excludeTerritoryAdjAtariOverride =
      Search::resolveExcludeTerritoryAdjacentToAtari(params, separateHumanEval) ? 1 : 0;
  }
  return nnInputParams;
}

// 목적: 신경망 정책 출력을 일반 분석의 policy/humanPolicy와 같은 JSON 배열로 바꾼다.
// 매개변수: nnOutput은 평가 결과, board는 평가한 국면이다.
// 반환값: 왼쪽 위부터 행 우선 순서이고 마지막이 pass인 길이 x*y+1 배열이다. 둘 수 없는 자리는 -1이다.
static json humanPolicyToJson(const NNOutput& nnOutput, const Board& board) {
  static constexpr int OUTPUT_PRECISION = 8;
  const int nnXLen = nnOutput.nnXLen;
  const int nnYLen = nnOutput.nnYLen;
  json policy = json::array();
  for(int y = 0; y < board.y_size; y++) {
    for(int x = 0; x < board.x_size; x++) {
      int pos = NNPos::xyToPos(x, y, nnXLen);
      policy.push_back(Global::roundDynamic(nnOutput.policyProbs[pos],OUTPUT_PRECISION));
    }
  }
  int passPos = NNPos::locToPos(Board::PASS_LOC, board.x_size, nnXLen, nnYLen);
  policy.push_back(Global::roundDynamic(nnOutput.policyProbs[passPos],OUTPUT_PRECISION));
  return policy;
}

// 목적: GTP 종료 판정과 동일하게 검색의 인위적인 편향을 제거한다.
// 매개변수: params는 요청에 적용할 원래 검색 설정이다.
// 반환값: 보수적 패스와 편향 제거 설정이 적용된 검색 설정이다.
static SearchParams getFinalStatusParams(const SearchParams& params) {
  SearchParams result = params;
  result.playoutDoublingAdvantage = 0.0;
  result.humanSLChosenMoveProp = 0.0;
  result.humanSLRootExploreProbWeightful = 0.0;
  result.humanSLRootExploreProbWeightless = 0.0;
  result.humanSLPlaExploreProbWeightful = 0.0;
  result.humanSLPlaExploreProbWeightless = 0.0;
  result.humanSLOppExploreProbWeightful = 0.0;
  result.humanSLOppExploreProbWeightless = 0.0;
  result.antiMirror = false;
  result.avoidRepeatedPatternUtility = 0.0;
  result.conservativePass = true;
  return result;
}

// 목적: GTP와 같은 조건에서 종료된 대국의 확정 착점 판정을 사용한다.
// 매개변수: hist는 현재 대국 이력과 규칙이다.
// 반환값: 확정 판정을 사용할 수 있으면 true다.
static bool hasFinishedStoneStatuses(const BoardHistory& hist) {
  return hist.isGameFinished && (
    (hist.rules.scoringRule == Rules::SCORING_AREA && !hist.rules.friendlyPassOk) ||
    hist.rules.scoringRule == Rules::SCORING_TERRITORY
  );
}

// 목적: Loc 색인 상태를 돌 색과 생사에 따른 행 우선 JSON 배열로 바꾼다.
// 매개변수: board는 돌 색과 판 크기, statuses는 Loc 색인 생사 상태다.
// 반환값: 살아 있는 흑백 B/W, 죽은 흑백 b/w, 빈칸 . 배열이다.
static json stoneStatusesToJson(const Board& board, const vector<bool>& statuses) {
  json result = json::array();
  for(int y = 0; y<board.y_size; y++) {
    for(int x = 0; x<board.x_size; x++) {
      Loc loc = Location::getLoc(x,y,board.x_size);
      const Color color = board.colors[loc];
      result.push_back(color == C_EMPTY ? "." :
        color == P_BLACK ? (statuses[loc] ? "B" : "b") : (statuses[loc] ? "W" : "w"));
    }
  }
  return result;
}

// 목적: 분석 응답에 사용할 판의 돌 색과 패 금지점을 행 우선 JSON 배열로 바꾼다.
// 매개변수: board는 현재 판이다.
// 반환값: 흑백 B/W, 빈칸 ., 패 금지점 !로 구성된 판 면적 크기의 배열이다.
static json boardStonesToJson(const Board& board) {
  json result = json::array();
  for(int y = 0; y<board.y_size; y++) {
    for(int x = 0; x<board.x_size; x++) {
      const Loc loc = Location::getLoc(x,y,board.x_size);
      const Color color = board.colors[loc];
      result.push_back(loc == board.ko_loc ? "!" :
        color == P_BLACK ? "B" : color == P_WHITE ? "W" : ".");
    }
  }
  return result;
}

// 목적: 공통 분석 보드 계약의 크기, 착점, 포획 수를 직렬화한다.
// 매개변수: board는 해당 턴의 판이다.
// 반환값: 행 우선 stones와 크기·포획 수를 담은 JSON 객체다.
static json boardToJson(const Board& board) {
  return {
    {"xSize", board.x_size},
    {"ySize", board.y_size},
    {"stones", boardStonesToJson(board)},
    {"numBlackCaptures", board.numBlackCaptures},
    {"numWhiteCaptures", board.numWhiteCaptures},
  };
}

// 목적: 생사 배열에 빈 단순패 금지점을 표시한다.
// 매개변수: board는 판, statuses는 Loc 색인 생사 상태다.
// 반환값: 행 우선 B/W/b/w/./! 배열을 stones로 담은 공통 보드 객체다.
static json aliveBoardToJson(const Board& board, const vector<bool>& statuses) {
  json result = boardToJson(board);
  result["stones"] = stoneStatusesToJson(board,statuses);
  if(board.ko_loc != Board::NULL_LOC) {
    const int x = Location::getX(board.ko_loc,board.x_size);
    const int y = Location::getY(board.ko_loc,board.x_size);
    result["stones"][y * board.x_size + x] = "!";
  }
  return result;
}

// 목적: GTP showboard와 같은 개행 정리 규칙을 적용해 판 정보를 만든다.
// 매개변수: board는 판, hist는 해당 수순의 이력이다.
// 반환값: GTP showboard 본문과 같은 문자열이다.
static string boardTextForShowboard(const Board& board, const BoardHistory& hist) {
  ostringstream out;
  hist.printBasicInfo(out,board);
  const string raw = out.str();
  string filtered;
  for(size_t i = 0; i<raw.size(); i++) {
    if(i > 0 && raw[i-1] == '\n' && raw[i] == '\n')
      continue;
    filtered += raw[i];
  }
  return Global::trim(filtered);
}

// 목적: 요청의 선택 턴을 GTP showboard 형식과 색 배열로 직렬화한다.
// 매개변수: id는 요청 식별자, turnNumber는 턴 번호, board와 hist는 그 턴의 판과 이력, nextPla는 다음 착점자다.
// 반환값: 검색 없이 완성된 showboard JSON 응답이다.
static json showboardToJson(const string& id, int turnNumber, const Board& board, const BoardHistory& hist, Player nextPla) {
  json ret;
  ret["id"] = id;
  ret["action"] = "showboard";
  ret["turnNumber"] = turnNumber;
  ret["isDuringSearch"] = false;
  ret["nextPlayer"] = nextPla == P_BLACK ? "B" : "W";
  ret["board"] = boardToJson(board);
  ret["boardText"] = boardTextForShowboard(board,hist);
  return ret;
}

// 목적: 목적지 착점 목록에 중복을 만들지 않으면서 새 착점을 덧붙인다.
// 매개변수: dst는 목적지 목록, src는 추가할 착점 목록이다.
// 반환값: 없음.
static void appendUniqueLocs(vector<Loc>& dst, const vector<Loc>& src) {
  for(Loc loc: src) {
    if(std::find(dst.begin(),dst.end(),loc) == dst.end())
      dst.push_back(loc);
  }
}

// 특정 턴과 플레이어에 적용할 includeMoves 항목이다.
struct IncludeMoveEntry {
  Player player;
  vector<Loc> moves;
};

struct AnalyzeRequest {
  int64_t internalId;
  AnalyzeRequestKind kind;
  string id;
  int turnNumber;
  int64_t priority;

  Board board;
  BoardHistory hist;
  Player nextPla;

  SearchParams params;
  Player perspective;
  int analysisPVLen;
  bool includeOwnership;
  bool includeOwnershipStdev;
  bool includeMovesOwnership;
  bool includeMovesOwnershipStdev;
  bool includePolicy;
  bool includePVVisits;
  bool includeNoResultValue;
  bool includePatterns;
  bool includeAlive;
  bool includeBoard;
  bool includeAliveBoard;
  bool includeFinalScore;
  bool patternsSuppressedByRulesSubstitution;

  bool reportDuringSearch;
  double reportDuringSearchEvery;
  double firstReportDuringSearchAfter;

  vector<int> avoidMoveUntilByLocBlack;
  vector<int> avoidMoveUntilByLocWhite;

  vector<Loc> includeMovesBlack;
  vector<Loc> includeMovesWhite;
  std::map<int, vector<IncludeMoveEntry>> includeMovesPerTurn;
  bool includeAllMoves;

  // human_policy 요청의 프로필 이름과 해석한 메타데이터다. 순서는 요청 순서다.
  vector<string> humanSLProfileNames;
  vector<SGFMetadata> humanSLProfiles;

  //Starts with STATUS_IN_QUEUE.
  //Thread that grabs it from queue it changes it to STATUS_POPPED
  //Once search is fully started thread sticks in its own thread index
  //At any point it may change to STATUS_TERMINATED.
  //If it ever gets to STATUS_POPPED or later, then the analysis thread is reponsible for writing the result, else the api thread is
  static constexpr int STATUS_IN_QUEUE = -1;
  static constexpr int STATUS_POPPED = -2;
  static constexpr int STATUS_TERMINATED = -3;
  std::atomic<int> status;
};

struct FinalScoreComputation {
  Player winner;
  double whiteMinusBlackScore;
  string scoreSource;
  vector<bool> isAlive;
};

// 목적: 최종 점수 계산값을 새 일반 분석 응답 형식으로 바꾼다.
// 매개변수: score는 승자와 백·흑 점수 차이를 담은 계산 결과다.
// 반환값: winner, result, 양수 margin을 담은 JSON 객체다.
static json finalScoreResultToJson(const FinalScoreComputation& score) {
  return {
    {"winner", score.winner == P_BLACK ? "B" : score.winner == P_WHITE ? "W" : "0"},
    {"result", formatFinalScore(score.winner,score.whiteMinusBlackScore)},
    {"margin", Global::roundDynamic(std::abs(score.whiteMinusBlackScore),8)},
  };
}


int MainCmds::analysis(const vector<string>& args) {
  Board::initHash();
  ScoreValue::initTables();
  Rand seedRand;

  ConfigParser cfg;
  string modelFile;
  string humanModelFile;
  bool numAnalysisThreadsCmdlineSpecified;
  int numAnalysisThreadsCmdline;
  bool quitWithoutWaiting;

  KataGoCommandLine cmd("Run KataGo parallel JSON-based analysis engine.");
  try {
    cmd.addConfigFileArg("","analysis_example.cfg");
    cmd.addModelFileArg();
    cmd.addHumanModelFileArg();
    cmd.setShortUsageArgLimit();
    cmd.addOverrideConfigArg();

    TCLAP::ValueArg<int> numAnalysisThreadsArg("","analysis-threads","Analyze up to this many positions in parallel. Equivalent to numAnalysisThreads in the config.",false,0,"THREADS");
    TCLAP::SwitchArg quitWithoutWaitingArg("","quit-without-waiting","When stdin is closed, quit quickly without waiting for queued tasks");
    cmd.add(numAnalysisThreadsArg);
    cmd.add(quitWithoutWaitingArg);
    cmd.parseArgs(args);

    modelFile = cmd.getModelFile();
    humanModelFile = cmd.getHumanModelFile();
    numAnalysisThreadsCmdlineSpecified = numAnalysisThreadsArg.isSet();
    numAnalysisThreadsCmdline = numAnalysisThreadsArg.getValue();
    quitWithoutWaiting = quitWithoutWaitingArg.getValue();

    cmd.getConfig(cfg);
  }
  catch (TCLAP::ArgException &e) {
    cerr << "Error: " << e.error() << " for argument " << e.argId() << endl;
    return 1;
  }
  cfg.applyAlias("numSearchThreadsPerAnalysisThread", "numSearchThreads");

  if(cfg.contains("numAnalysisThreads") && numAnalysisThreadsCmdlineSpecified)
    throw StringError("When specifying numAnalysisThreads in the config (" + cfg.getFileName() + "), it is redundant and disallowed to also specify it via -analysis-threads");

  const int numAnalysisThreads = numAnalysisThreadsCmdlineSpecified ? numAnalysisThreadsCmdline : cfg.getInt("numAnalysisThreads",1,16384);
  if(numAnalysisThreads <= 0 || numAnalysisThreads > 16384)
    throw StringError("Invalid value for numAnalysisThreads: " + Global::intToString(numAnalysisThreads));

  const bool forDeterministicTesting =
    cfg.contains("forDeterministicTesting") ? cfg.getBool("forDeterministicTesting") : false;
  if(forDeterministicTesting)
    seedRand.init("forDeterministicTesting");

  const bool logToStdoutDefault = false;
  const bool logToStderrDefault = true;
  Logger logger(&cfg, logToStdoutDefault, logToStderrDefault);
  const bool logToStderr = logger.isLoggingToStderr();

  logger.write("Analysis Engine starting...");
  logger.write(Version::getKataGoVersionForHelp());
  if(!logToStderr) {
    cerr << Version::getKataGoVersionForHelp() << endl;
  }

  const bool logAllRequests = cfg.contains("logAllRequests") ? cfg.getBool("logAllRequests") : false;
  const bool logAllResponses = cfg.contains("logAllResponses") ? cfg.getBool("logAllResponses") : false;
  const bool logErrorsAndWarnings = cfg.contains("logErrorsAndWarnings") ? cfg.getBool("logErrorsAndWarnings") : true;
  const bool logSearchInfo = cfg.contains("logSearchInfo") ? cfg.getBool("logSearchInfo") : false;

  const bool warnUnusedFields = cfg.contains("warnUnusedFields") ? cfg.getBool("warnUnusedFields") : true;

  auto loadParams = [&humanModelFile](ConfigParser& config, SearchParams& params, Player& perspective, Player defaultPerspective) {
    bool hasHumanModel = humanModelFile != "";
    params = Setup::loadSingleParams(config,Setup::SETUP_FOR_ANALYSIS,hasHumanModel);
    perspective = Setup::parseReportAnalysisWinrates(config,defaultPerspective);
    //Set a default for conservativePass that differs from matches or selfplay
    if(!config.contains("conservativePass"))
      params.conservativePass = true;
  };

  SearchParams defaultParams;
  Player defaultPerspective;
  loadParams(cfg, defaultParams, defaultPerspective, C_EMPTY);

  std::unique_ptr<PatternBonusTable> patternBonusTable = nullptr;
  {
    std::vector<std::unique_ptr<PatternBonusTable>> tables = Setup::loadAvoidSgfPatternBonusTables(cfg,logger);
    testAssert(tables.size() == 1);
    patternBonusTable = std::move(tables[0]);
  }

  const int analysisPVLen = cfg.contains("analysisPVLen") ? cfg.getInt("analysisPVLen",1,100) : 15;
  const bool assumeMultipleStartingBlackMovesAreHandicap =
    cfg.contains("assumeMultipleStartingBlackMovesAreHandicap") ? cfg.getBool("assumeMultipleStartingBlackMovesAreHandicap") : true;
  const bool preventEncore = cfg.contains("preventCleanupPhase") ? cfg.getBool("preventCleanupPhase") : true;

  NNEvaluator* nnEval = NULL;
  NNEvaluator* humanEval = NULL;
  {
    Setup::initializeSession(cfg);
    const int expectedConcurrentEvals = numAnalysisThreads * defaultParams.numThreads;
    const bool defaultRequireExactNNLen = false;
    const bool disableFP16 = false;
    const string expectedSha256 = "";
    nnEval = Setup::initializeNNEvaluator(
      modelFile,modelFile,expectedSha256,cfg,logger,seedRand,expectedConcurrentEvals,
      NNPos::MAX_BOARD_LEN,NNPos::MAX_BOARD_LEN,Setup::MaxBatchSizeRequest::requireFromConfig(),defaultRequireExactNNLen,disableFP16,
      Setup::SETUP_FOR_ANALYSIS
    );
    if(humanModelFile != "") {
      humanEval = Setup::initializeNNEvaluator(
        humanModelFile,humanModelFile,expectedSha256,cfg,logger,seedRand,expectedConcurrentEvals,
        NNPos::MAX_BOARD_LEN,NNPos::MAX_BOARD_LEN,Setup::MaxBatchSizeRequest::requireFromConfig(),defaultRequireExactNNLen,disableFP16,
        Setup::SETUP_FOR_ANALYSIS
      );
      if(!humanEval->requiresSGFMetadata()) {
        string warning;
        warning += "WARNING: Human model was not trained from SGF metadata to vary by rank! Did you pass the wrong model for -human-model?\n";
        logger.write(warning);
        if(!logToStderr)
          cerr << warning << endl;
      }
    }
  }

#ifndef USE_EIGEN_BACKEND
  {
    int nnMaxBatchSizeTotal = nnEval->getNumGpus() * nnEval->getMaxBatchSize();
    int numThreadsTotal = defaultParams.numThreads * numAnalysisThreads;
    if(nnMaxBatchSizeTotal * 1.5 <= numThreadsTotal) {
      logger.write(
        Global::strprintf(
          "Note: nnMaxBatchSize * number of GPUs (%d) is smaller than numSearchThreads * numAnalysisThreads (%d)",
          nnMaxBatchSizeTotal, numThreadsTotal
        )
      );
      logger.write("The number of simultaneous threads that might query the GPU could be larger than the batch size that the GPU will handle at once.");
      logger.write("It may improve performance to increase nnMaxBatchSize, unless you are constrained on GPU memory.");
    }
  }
#endif

  //Check for unused config keys
  cfg.warnUnusedKeys(cerr,&logger);
  Setup::maybeWarnHumanSLParams(defaultParams,nnEval,humanEval,cerr,&logger);

  logger.write("Loaded config "+ cfg.getFileName());
  logger.write("Loaded model "+ modelFile);
  cmd.logOverrides(logger);

  if(humanModelFile != "" && !cfg.contains("humanSLProfile") && humanEval->requiresSGFMetadata()) {
    logger.write("Warning: Provided -human-model but humanSLProfile is not yet set. The human SL model will only be used on queries that provide humanSLProfile in overrideSettings.");
    if(!logger.isLoggingToStderr())
      cerr << "Warning: Provided -human-model but humanSLProfile is not yet set. The human SL model will only be used on queries that provide humanSLProfile in overrideSettings." << endl;
  }

  //Expected possible keys for queries
  const std::set<std::string> expectedKeys = {
    "id",
    "action",
    "terminateId",
    "turnNumbers",
    "boardXSize",
    "boardYSize",
    "initialStones",
    "moves",
    "initialPlayer",
    "analyzeTurns",
    "priorities",
    "rules",
    "komi",
    "whiteHandicapBonus",
    "overrideSettings",
    "maxVisits",
    "analysisPVLen",
    "rootFpuReductionMax",
    "rootPolicyTemperature",
    "includeMovesOwnership",
    "includeMovesOwnershipStdev",
    "includeOwnership",
    "includeOwnershipStdev",
    "includePolicy",
    "includePVVisits",
    "includeNoResultValue",
    "includePatterns",
    "includeAlive",
    "includeBoard",
    "includeAliveBoard",
    "includeFinalScore",
    "reportDuringSearchEvery",
    "firstReportDuringSearchAfter",
    "priority",
    "allowMoves",
    "avoidMoves",
    "includeMoves",
    "includeAllMoves",
    "includeMovesMinVisits",
    "humanSLProfiles"
  };

  ThreadSafeQueue<string*> toWriteQueue;
  auto writeLoop = [&toWriteQueue,&logAllResponses,&logger]() {
    while(true) {
      string* message;
      bool suc = toWriteQueue.waitPop(message);
      if(!suc)
        break;
      cout << *message << endl;
      if(logAllResponses)
        logger.write("Response: " + *message);
      delete message;
    }
  };

  auto pushToWrite = [&toWriteQueue](string* s) {
    bool suc = toWriteQueue.forcePush(s);
    if(!suc)
      delete s;
  };

  ThreadSafePriorityQueue<std::pair<int64_t,int64_t>, AnalyzeRequest*> toAnalyzeQueue;
  int64_t numRequestsSoFar = 0; // Used as tie breaker for requests with same priority
  int64_t internalIdCounter = 0; // Counter for internalId on requests.

  //Open requests, keyed by internalId, mutexed by the mutex
  std::mutex openRequestsMutex;
  std::map<int64_t, AnalyzeRequest*> openRequests;

  auto reportError = [&pushToWrite,&logger,&logErrorsAndWarnings](const string& s) {
    json ret;
    ret["error"] = s;
    pushToWrite(new string(ret.dump()));
    if(logErrorsAndWarnings)
      logger.write("Error: " + ret.dump());
  };
  auto reportErrorForId = [&pushToWrite,&logger,&logErrorsAndWarnings](const string& id, const string& field, const string& s) {
    json ret;
    ret["id"] = id;
    ret["field"] = field;
    ret["error"] = s;
    pushToWrite(new string(ret.dump()));
    if(logErrorsAndWarnings)
      logger.write("Error: " + ret.dump());
  };
  auto reportWarningForId = [&pushToWrite,&logger,&logErrorsAndWarnings](const string& id, const string& field, const string& s) {
    json ret;
    ret["id"] = id;
    ret["field"] = field;
    ret["warning"] = s;
    pushToWrite(new string(ret.dump()));
    if(logErrorsAndWarnings)
      logger.write("Warning: " + ret.dump());
  };

  //Report analysis for which we don't actually have results. This is used when something is user-terminated before being actually
  //analyzed properly. Only used outside of search too
  auto reportNoAnalysis = [&pushToWrite](const AnalyzeRequest* request) {
    json ret;
    ret["id"] = request->id;
    ret["turnNumber"] = request->turnNumber;
    ret["isDuringSearch"] = false;
    ret["noResults"] = true;
    pushToWrite(new string(ret.dump()));
  };

  // 목적: GTP와 같은 종료 판정·원래덤 검색으로 최종 점수를 계산한다.
  // 매개변수: request는 현재 턴과 검색 설정, bot은 재사용할 검색기, needAlive는 첫 ownership 필요 여부, score는 결과 저장소다.
  // 반환값: 점수 계산이 끝나면 true, 취소되면 false다.
  auto computeFinalScore = [](const AnalyzeRequest* request, AsyncBot* bot, bool needAlive, FinalScoreComputation& score) {
    SearchParams finalScoreParams = getFinalStatusParams(request->params);
    Board board = request->board;
    BoardHistory hist = request->hist;
    Player pla = request->nextPla;

    bot->setParams(finalScoreParams);
    bot->setPosition(pla,board,hist);
    bot->setAlwaysIncludeOwnerMap(false);
    vector<int> noAvoidMovesBlack;
    vector<int> noAvoidMovesWhite;
    bot->setAvoidMoveUntilByLoc(noAvoidMovesBlack,noAvoidMovesWhite);
    vector<Loc> noIncludeMovesBlack;
    vector<Loc> noIncludeMovesWhite;
    bot->setIncludeMoves(noIncludeMovesBlack,noIncludeMovesWhite);

    score.winner = C_EMPTY;
    score.whiteMinusBlackScore = 0.0;
    score.isAlive.clear();
    if(hasFinishedStoneStatuses(hist)) {
      score.winner = hist.winner;
      score.whiteMinusBlackScore = hist.finalWhiteMinusBlackScore;
      score.scoreSource = "finished";
      if(needAlive)
        score.isAlive = PlayUtils::computeAnticipatedStatusesSimple(board,hist);
    }
    else {
      // ownership 요청의 첫 원래덤은 computeLeadCancellable이 별도 100회·스레드 20배 예산으로 처리한다.
      // 여기 전달하는 예산은 덤 조정의 후속 검색이므로 기존 50회·스레드 10배를 유지한다.
      const int64_t numVisits = std::max((int64_t)50,(int64_t)finalScoreParams.numThreads * 10);
      float leadBuf;
      vector<double> initialOwnership;
      // 목적: 점수 검색 중 취소 요청을 감지한다.
      // 매개변수: request는 캡처하며 직접 전달되는 값은 없다.
      // 반환값: 종료 요청을 받으면 true다.
      std::function<bool()> shouldStopEarly = [request]() {
        return request->status.load(std::memory_order_acquire) == AnalyzeRequest::STATUS_TERMINATED;
      };
      bool completed = PlayUtils::computeLeadCancellable(
        bot->getSearchStopAndWait(),NULL,board,hist,pla,numVisits,OtherGameProperties(),shouldStopEarly,leadBuf,
        needAlive ? &initialOwnership : nullptr
      );
      if(!completed)
        return false;
      if(needAlive) {
        const Search* search = bot->getSearchStopAndWait();
        score.isAlive = PlayUtils::computeAnticipatedStatusesFromOwnership(
          board,initialOwnership,search->nnXLen,search->nnYLen
        );
      }
      double lead = leadBuf;
      if(hist.rules.gameResultWillBeInteger())
        lead = round(lead);
      else
        lead = round(lead+0.5)-0.5;
      score.whiteMinusBlackScore = lead;
      score.winner = lead > 0 ? P_WHITE : lead < 0 ? P_BLACK : C_EMPTY;
      score.scoreSource = "estimated";
    }
    return request->status.load(std::memory_order_acquire) != AnalyzeRequest::STATUS_TERMINATED;
  };

  //Returns false if no analysis was reportable due to there being no root node or search results.
  auto reportAnalysis = [&preventEncore,&pushToWrite,&reportWarningForId,&computeFinalScore](const AnalyzeRequest* request, const Search* search, bool isDuringSearch, AsyncBot* bot) {
    json ret;
    ret["id"] = request->id;
    ret["turnNumber"] = request->turnNumber;
    ret["isDuringSearch"] = isDuringSearch;

    bool success = search->getAnalysisJson(
      request->perspective,
      request->analysisPVLen, preventEncore, request->includePolicy,
      request->includeOwnership,request->includeOwnershipStdev,
      request->includeMovesOwnership,request->includeMovesOwnershipStdev,
      request->includePVVisits,
      request->includeNoResultValue,
      ret
    );

    if(success && !isDuringSearch && request->includeBoard)
      ret["board"] = boardToJson(request->board);

    if(success && !isDuringSearch && (request->includeAlive || (request->includeAliveBoard && !request->includeFinalScore))) {
      const Board& board = search->rootBoard;
      const BoardHistory& hist = search->rootHistory;
      vector<bool> isAlive;
      if(hasFinishedStoneStatuses(hist))
        isAlive = PlayUtils::computeAnticipatedStatusesSimple(board,hist);
      else {
        const vector<double> ownership = search->getAverageTreeOwnership();
        isAlive = PlayUtils::computeAnticipatedStatusesFromOwnership(
          board,ownership,search->nnXLen,search->nnYLen
        );
      }
      if(request->includeAlive)
        ret["alive"] = stoneStatusesToJson(board,isAlive);
      if(request->includeAliveBoard && !request->includeFinalScore)
        ret["aliveBoard"] = aliveBoardToJson(board,isAlive);
    }

    if(success && request->includePatterns && !isDuringSearch) {
      ret["patterns"] = json::array();
      if(!request->patternsSuppressedByRulesSubstitution) {
        try {
          GoPattern::DetectionResult result = GoPattern::detect(request->board,request->hist);
          for(const GoPattern::Pattern& pattern: result.patterns)
            ret["patterns"].push_back(GoPattern::toJson(pattern,request->board));
          for(const string& warning: result.warnings)
            reportWarningForId(request->id,"patterns",warning);
          if(result.truncated)
            reportWarningForId(request->id,"patterns","Pattern output exceeded 256 entries and was truncated");
        }
        catch(const std::exception& e) {
          reportWarningForId(request->id,"patterns","Pattern detection failed: " + string(e.what()));
        }
        catch(...) {
          reportWarningForId(request->id,"patterns","Pattern detection failed with an unknown error");
        }
      }
    }

    if(success && !isDuringSearch && request->includeFinalScore) {
      FinalScoreComputation score;
      if(!computeFinalScore(request,bot,request->includeAliveBoard,score))
        return false;
      ret["finalScoreResult"] = finalScoreResultToJson(score);
      if(request->includeAliveBoard)
        ret["aliveBoard"] = aliveBoardToJson(request->board,score.isAlive);
    }

    if(success)
      pushToWrite(new string(ret.dump()));
    return success;
  };

  // 목적: 요청 위치의 확정 또는 추정 최종 점수를 계산해 간결한 JSON 응답을 기록한다.
  // 매개변수: request는 위치와 검색 설정을 제공하고, bot은 미종료 위치의 점수를 추정하는 검색 상태를 제공한다.
  // 반환값: 점수를 출력하면 true, 계산 도중 취소되면 false를 반환한다.
  auto reportFinalScore = [&pushToWrite,&computeFinalScore](const AnalyzeRequest* request, AsyncBot* bot) {
    FinalScoreComputation score;
    if(!computeFinalScore(request,bot,request->includeAlive || request->includeAliveBoard,score))
      return false;

    json ret;
    ret["id"] = request->id;
    ret["action"] = "final_score";
    ret["turnNumber"] = request->turnNumber;
    ret["isDuringSearch"] = false;
    ret["winner"] = score.winner == P_BLACK ? "B" : score.winner == P_WHITE ? "W" : "0";
    ret["finalScore"] = formatFinalScore(score.winner,score.whiteMinusBlackScore);
    ret["finalWhiteMinusBlackScore"] = Global::roundDynamic(score.whiteMinusBlackScore,8);
    ret["scoreSource"] = score.scoreSource;
    if(request->includeAlive)
      ret["alive"] = stoneStatusesToJson(request->board,score.isAlive);
    if(request->includeAliveBoard) {
      ret["nextPlayer"] = request->nextPla == P_BLACK ? "B" : "W";
      ret["aliveBoard"] = aliveBoardToJson(request->board,score.isAlive);
    }
    pushToWrite(new string(ret.dump()));
    return true;
  };

  // 목적: 요청 위치의 착점별 생사를 GTP 판정 절차로 계산해 기록한다.
  // 매개변수: request는 위치와 요청 종류, bot은 필요한 ownership 검색기다.
  // 반환값: 응답을 기록하면 true, 취소되면 false다.
  auto reportStoneStatus = [&pushToWrite](const AnalyzeRequest* request, AsyncBot* bot) {
    SearchParams statusParams = getFinalStatusParams(request->params);
    const Board& board = request->board;
    const BoardHistory& hist = request->hist;
    const Player pla = request->nextPla;

    bot->setParams(statusParams);
    bot->setPosition(pla,board,hist);
    bot->setAlwaysIncludeOwnerMap(false);

    if(request->status.load(std::memory_order_acquire) == AnalyzeRequest::STATUS_TERMINATED)
      return false;

    vector<bool> isAlive;
    if(hasFinishedStoneStatuses(hist))
      isAlive = PlayUtils::computeAnticipatedStatusesSimple(board,hist);
    else {
      const int64_t numVisits = std::max((int64_t)100,(int64_t)statusParams.numThreads * 20);
      vector<double> ownership;
      // 목적: 독립 착점 상태 검색 중 종료 요청을 감지한다.
      // 매개변수: 요청 상태를 캡처하므로 별도 매개변수는 없다.
      // 반환값: 종료 요청을 받았으면 true다.
      std::function<bool()> shouldStopEarly = [request]() {
        return request->status.load(std::memory_order_acquire) == AnalyzeRequest::STATUS_TERMINATED;
      };
      isAlive = PlayUtils::computeAnticipatedStatusesWithOwnership(
        bot->getSearchStopAndWait(),board,hist,pla,numVisits,ownership,&shouldStopEarly
      );
      if(ownership.empty())
        return false;
    }

    if(request->status.load(std::memory_order_acquire) == AnalyzeRequest::STATUS_TERMINATED)
      return false;

    json ret;
    ret["id"] = request->id;
    ret["turnNumber"] = request->turnNumber;
    ret["isDuringSearch"] = false;
    testAssert(request->kind == AnalyzeRequestKind::ALIVE);
    ret["action"] = "alive";
    ret["alive"] = stoneStatusesToJson(board,isAlive);
    pushToWrite(new string(ret.dump()));
    return true;
  };

  // 목적: 탐색 없이 요청 국면을 프로필마다 사람 모델로 한 번씩 평가해 human_policy 응답을 기록한다.
  //       캐시에 없는 프로필 행은 evaluateMany로 함께 대기열에 넣어 한 배치에 모일 수 있게 한다.
  // 매개변수: request는 국면, 검색 설정, 프로필 목록을 담은 human_policy 요청이다.
  // 반환값: 응답을 기록하면 true, 종료 요청 등으로 기록하지 않았으면 false다.
  auto reportHumanPolicy = [&pushToWrite,&nnEval,&humanEval](const AnalyzeRequest* request) {
    testAssert(request->kind == AnalyzeRequestKind::HUMAN_POLICY);
    if(request->status.load(std::memory_order_acquire) == AnalyzeRequest::STATUS_TERMINATED)
      return false;

    // 해석 단계와 같은 규칙으로 평가기를 고른다. 해석 단계에서 이미 거른 경우라 여기서 없으면 응답하지 않는다.
    NNEvaluator* evaluator = NULL;
    const NNEvaluator* separateHumanEval = NULL;
    if(humanEval != NULL && humanEval->requiresSGFMetadata()) {
      evaluator = humanEval;
      separateHumanEval = humanEval;
    }
    else if(nnEval->requiresSGFMetadata())
      evaluator = nnEval;
    if(evaluator == NULL)
      return false;

    const size_t numProfiles = request->humanSLProfiles.size();
    testAssert(numProfiles > 0 && numProfiles == request->humanSLProfileNames.size());
    const MiscNNInputParams nnInputParams =
      makeHumanPolicyNNInputParams(request->params,request->nextPla,separateHumanEval);

    std::unique_ptr<NNResultBuf[]> resultBufs(new NNResultBuf[numProfiles]);
    vector<NNResultBuf*> bufPtrs(numProfiles);
    vector<const SGFMetadata*> sgfMetas(numProfiles);
    for(size_t i = 0; i<numProfiles; i++) {
      testAssert(request->humanSLProfiles[i].initialized);
      bufPtrs[i] = &resultBufs[i];
      sgfMetas[i] = &request->humanSLProfiles[i];
    }
    // 일반 분석의 루트 평가는 소유권을 포함해 캐시에 저장하므로 같은 값을 요청해 캐시 항목을 그대로 공유한다.
    const bool skipCache = false;
    const bool includeOwnerMap = true;
    evaluator->evaluateMany(
      request->board,request->hist,request->nextPla,sgfMetas,nnInputParams,bufPtrs,skipCache,includeOwnerMap
    );

    if(request->status.load(std::memory_order_acquire) == AnalyzeRequest::STATUS_TERMINATED)
      return false;

    json ret;
    ret["id"] = request->id;
    ret["action"] = "human_policy";
    ret["turnNumber"] = request->turnNumber;
    ret["isDuringSearch"] = false;
    ret["nextPlayer"] = request->nextPla == P_BLACK ? "B" : "W";
    ret["humanSLProfiles"] = request->humanSLProfileNames;
    json policies = json::array();
    for(size_t i = 0; i<numProfiles; i++) {
      testAssert(resultBufs[i].hasResult && resultBufs[i].result != nullptr);
      policies.push_back(humanPolicyToJson(*resultBufs[i].result,request->board));
    }
    ret["humanPolicies"] = policies;
    pushToWrite(new string(ret.dump()));
    return true;
  };

  // Common eval cache for all analysis threads
  std::shared_ptr<EvalCacheTable> evalCache = nullptr;
  if(defaultParams.useEvalCache) {
    evalCache = std::make_shared<EvalCacheTable>(defaultParams.subtreeValueBiasTableNumShards);
  }

  auto analysisLoop = [
    &logger,&toAnalyzeQueue,&reportAnalysis,&reportFinalScore,&reportStoneStatus,&reportHumanPolicy,&reportNoAnalysis,&logSearchInfo,&nnEval,&openRequestsMutex,&openRequests
  ](AsyncBot* bot, int threadIdx) {
    while(true) {
      std::pair<std::pair<int64_t,int64_t>,AnalyzeRequest*> analysisItem;
      bool suc = toAnalyzeQueue.waitPop(analysisItem);
      if(!suc)
        break;
      AnalyzeRequest* request = analysisItem.second;
      int expected = AnalyzeRequest::STATUS_IN_QUEUE;
      //If it's already terminated, then there's nothing for us to do
      if(!request->status.compare_exchange_strong(expected, AnalyzeRequest::STATUS_POPPED, std::memory_order_acq_rel)) {
        testAssert(expected == AnalyzeRequest::STATUS_TERMINATED);
      }
      //Else, the request is live and we marked it as popped
      else {
        if(request->kind != AnalyzeRequestKind::ANALYSIS) {
          int expected2 = AnalyzeRequest::STATUS_POPPED;
          if(!request->status.compare_exchange_strong(expected2,threadIdx,std::memory_order_acq_rel)) {
            testAssert(expected2 == AnalyzeRequest::STATUS_TERMINATED);
            reportNoAnalysis(request);
          }
          else {
            bool responseWritten;
            if(request->kind == AnalyzeRequestKind::FINAL_SCORE)
              responseWritten = reportFinalScore(request,bot);
            else if(request->kind == AnalyzeRequestKind::HUMAN_POLICY)
              responseWritten = reportHumanPolicy(request);
            else
              responseWritten = reportStoneStatus(request,bot);
            if(!responseWritten)
              reportNoAnalysis(request);
          }
        }
        else {
          testAssert(request->kind == AnalyzeRequestKind::ANALYSIS);

          bot->setPosition(request->nextPla,request->board,request->hist);
          bot->setAlwaysIncludeOwnerMap(
            request->includeOwnership ||
            request->includeOwnershipStdev ||
            request->includeMovesOwnership ||
            request->includeMovesOwnershipStdev ||
            request->includeAlive ||
            (request->includeAliveBoard && !request->includeFinalScore)
          );
          bot->setParams(request->params);
          bot->setAvoidMoveUntilByLoc(request->avoidMoveUntilByLocBlack,request->avoidMoveUntilByLocWhite);
          if(request->includeAllMoves)
            bot->setIncludeAllMoves();
          else
            bot->setIncludeMoves(request->includeMovesBlack,request->includeMovesWhite);

          Player pla = request->nextPla;
          double searchFactor = 1.0;

          //Handle termination between the time we pop and the search starts
          std::function<void()> onSearchBegun = [&request,&bot,&threadIdx]() {
            //Try to record that we're handling this request and indicate that the search is started by this thread
            int expected2 = AnalyzeRequest::STATUS_POPPED;
            //If it was terminated, then stop our search
            if(!request->status.compare_exchange_strong(expected2, threadIdx, std::memory_order_acq_rel)) {
              testAssert(expected2 == AnalyzeRequest::STATUS_TERMINATED);
              bot->stopWithoutWait();
            }
          };

          if(request->reportDuringSearch) {
            std::function<void(const Search* search)> callback = [&request,&reportAnalysis](const Search* search) {
              const bool isDuringSearch = true;
              reportAnalysis(request,search,isDuringSearch,nullptr);
            };
            bot->genMoveSynchronousAnalyze(
              pla, TimeControls(), searchFactor,
              request->reportDuringSearchEvery, request->firstReportDuringSearchAfter,
              callback, onSearchBegun
            );
          }
          else {
            bot->genMoveSynchronous(pla, TimeControls(), searchFactor, onSearchBegun);
          }

          if(logSearchInfo) {
            ostringstream sout;
            PlayUtils::printGenmoveLog(sout,bot->getSearch(),nnEval,Board::NULL_LOC,NAN,request->perspective,false);
            logger.write(sout.str());
          }

          {
            const bool isDuringSearch = false;
            const Search* search = bot->getSearch();
            bool analysisWritten = reportAnalysis(request,search,isDuringSearch,bot);
            //If the search didn't have any root or root neural net output, it must have been interrupted and we must be quitting imminently
            if(!analysisWritten) {
              //If the reason we stopped was because we noticed a terminate, then we will write out a dummy response even if we didn't have
              //enough info to generate a real one, to fulfill a promise in the API docs that we always write something.
              if(request->status.load(std::memory_order_acquire) == AnalyzeRequest::STATUS_TERMINATED)
                reportNoAnalysis(request);
              //Otherwise, this case is only possible if we're just shutting down
              else
                logger.write("Note: Search quitting due to no visits - this is normal and possible when shutting down but a bug under any other situation.");
            }
          }
        }
      }

      //Free up bot resources in case it's a while before we do more search
      bot->clearSearch();

      //This request is no longer open
      {
        std::lock_guard<std::mutex> lock(openRequestsMutex);
        openRequests.erase(request->internalId);
      }
      delete request;
    }
  };
  auto analysisLoopProtected = [&logger,&analysisLoop](AsyncBot* bot, int threadIdx) {
    Logger::logThreadUncaught("analysis loop", &logger, [&](){ analysisLoop(bot, threadIdx); });
  };

  vector<std::thread> threads;
  std::thread write_thread = std::thread(writeLoop);
  vector<AsyncBot*> bots;
  for(int threadIdx = 0; threadIdx<numAnalysisThreads; threadIdx++) {
    string searchRandSeed = Global::uint64ToHexString(seedRand.nextUInt64()) + Global::uint64ToHexString(seedRand.nextUInt64());
    AsyncBot* bot = new AsyncBot(defaultParams, nnEval, humanEval, &logger, searchRandSeed);
    bot->setCopyOfExternalPatternBonusTable(patternBonusTable);
    bot->setExternalEvalCache(evalCache);
    threads.emplace_back(analysisLoopProtected,bot,threadIdx);
    bots.push_back(bot);
  }

  logger.write("Analyzing up to " + Global::intToString(numAnalysisThreads) + " positions at a time in parallel");
  logger.write("Started, ready to begin handling requests");
  if(!logToStderr) {
    cerr << "Started, ready to begin handling requests" << endl;
  }

  auto terminateRequest = [&bots,&reportNoAnalysis](AnalyzeRequest* request) {
    //Firstly, flag the request as terminated
    int prevStatus = request->status.exchange(AnalyzeRequest::STATUS_TERMINATED,std::memory_order_acq_rel);
    //Already terminated? Nothing to do.
    if(prevStatus == AnalyzeRequest::STATUS_TERMINATED)
    {}
    //No thread claimed it, so it's up to us to write the result
    else if(prevStatus == AnalyzeRequest::STATUS_IN_QUEUE) {
      reportNoAnalysis(request);
    }
    //A thread popped it. That thread will notice that it's terminated once it tries to put its thread idx in, so we need not do anything.
    else if(prevStatus == AnalyzeRequest::STATUS_POPPED)
    {}
    //A thread started searching it and put its thread idx in
    else {
      testAssert(prevStatus >= 0);
      //We've already set the above status to terminated so when the thread terminates due to our killing it below, it will see this.
      //Or else the thread has already done so, in which case it's already properly written a result, also fine.
      int threadIdx = prevStatus;
      //Terminate it by thread index
      bots[threadIdx]->stopWithoutWait();
    }
  };

  auto requestLoop = [&]() {
    string line;
    json input;
    while(getline(cin,line)) {
      line = Global::trim(line);
      if(line.length() == 0)
        continue;

      if(logAllRequests)
        logger.write("Request: " + line);

      try {
        input = json::parse(line);
      }
      catch(nlohmann::detail::exception& e) {
        reportError(e.what() + string(" - could not parse input line as json request: ") + line);
        continue;
      }

      if(!input.is_object()) {
        reportError("Request line was valid json but was not an object, ignoring: " + input.dump());
        continue;
      }

      if(input.find("id") == input.end() || !input["id"].is_string()) {
        reportError("Request must have a string \"id\" field");
        continue;
      }

      AnalyzeRequest rbase;
      rbase.id = input["id"].get<string>();

      if(input.contains("includeSeki")) {
        reportErrorForId(rbase.id,"includeSeki","includeSeki has been removed; use includeAlive for B/W/b/w/. stone statuses");
        continue;
      }

      //Special actions
      AnalyzeRequestKind requestKind = AnalyzeRequestKind::ANALYSIS;
      if(input.find("action") != input.end() && input["action"].is_string()) {
        string action = input["action"].get<string>();
        if(action == "query_version") {
          input["version"] = Version::getKataGoVersion();
          input["git_hash"] = Version::getGitRevision();
          pushToWrite(new string(input.dump()));
        }
        else if(action == "query_models") {
          input["models"] = json::array();
          if(nnEval != NULL) {
            json modelInfo;
            modelInfo["name"] = nnEval->getModelName();
            modelInfo["internalName"] = nnEval->getInternalModelName();
            modelInfo["maxBatchSize"] = nnEval->getMaxBatchSize();
            modelInfo["usesHumanSLProfile"] = nnEval->requiresSGFMetadata();
            modelInfo["version"] = nnEval->getModelVersion();
            modelInfo["usingFP16"] = nnEval->getUsingFP16Mode().toString();
            input["models"].push_back(modelInfo);
          }
          if(humanEval != NULL) {
            json modelInfo;
            modelInfo["name"] = humanEval->getModelName();
            modelInfo["internalName"] = humanEval->getInternalModelName();
            modelInfo["maxBatchSize"] = humanEval->getMaxBatchSize();
            modelInfo["usesHumanSLProfile"] = humanEval->requiresSGFMetadata();
            modelInfo["version"] = humanEval->getModelVersion();
            modelInfo["usingFP16"] = humanEval->getUsingFP16Mode().toString();
            input["models"].push_back(modelInfo);
          }
          pushToWrite(new string(input.dump()));
        }
        else if(action == "clear_cache") {
          //This should be thread-safe.
          nnEval->clearCache();
          if(humanEval != NULL)
            humanEval->clearCache();
          if(evalCache != nullptr)
            evalCache->clear();
          pushToWrite(new string(input.dump()));
        }
        else if(action == "terminate") {

          bool terminateIdFound = false;
          string terminateId;
          if(input.find("terminateId") != input.end() && input["terminateId"].is_string()) {
            terminateId = input["terminateId"].get<string>();
            terminateIdFound = true;
          }
          if(!terminateIdFound) {
            reportErrorForId(rbase.id, "terminateId", "Requests for a terminate action must have a string \"terminateId\" field");
            continue;
          }

          bool hasTurnNumbers = false;
          vector<int> turnNumbers;
          if(input.find("turnNumbers") != input.end()) {
            try {
              turnNumbers = input["turnNumbers"].get<vector<int> >();
              hasTurnNumbers = true;
            }
            catch(nlohmann::detail::exception&) {
              reportErrorForId(rbase.id, "turnNumbers", "If provided, must be an array of integers indicating turns to terminate");
              continue;
            }
          }

          {
            std::lock_guard<std::mutex> lock(openRequestsMutex);
            std::set<int> turnNumbersSet(turnNumbers.begin(),turnNumbers.end());
            for(auto it = openRequests.begin(); it != openRequests.end(); ++it) {
              AnalyzeRequest* request = it->second;
              if(request->id == terminateId && (!hasTurnNumbers || (turnNumbersSet.find(request->turnNumber) != turnNumbersSet.end())))
                terminateRequest(request);
            }
          }
          pushToWrite(new string(input.dump()));
        }
        else if(action == "terminate_all") {
          bool hasTurnNumbers = false;
          vector<int> turnNumbers;
          if(input.find("turnNumbers") != input.end()) {
            try {
              turnNumbers = input["turnNumbers"].get<vector<int> >();
              hasTurnNumbers = true;
            }
            catch(nlohmann::detail::exception&) {
              reportErrorForId(rbase.id, "turnNumbers", "If provided, must be an array of integers indicating turns to terminate");
              continue;
            }
          }

          {
            std::lock_guard<std::mutex> lock(openRequestsMutex);
            std::set<int> turnNumbersSet(turnNumbers.begin(),turnNumbers.end());
            for(auto it = openRequests.begin(); it != openRequests.end(); ++it) {
              AnalyzeRequest* request = it->second;
              if(!hasTurnNumbers || (turnNumbersSet.find(request->turnNumber) != turnNumbersSet.end()))
                terminateRequest(request);
            }
          }
          pushToWrite(new string(input.dump()));
        }
        else if(action == "final_score") {
          requestKind = AnalyzeRequestKind::FINAL_SCORE;
        }
        else if(action == "alive") {
          requestKind = AnalyzeRequestKind::ALIVE;
        }
        else if(action == "showboard") {
          requestKind = AnalyzeRequestKind::SHOWBOARD;
        }
        else if(action == "human_policy") {
          // 사람 모델이 없는 엔진에서는 프로필을 평가할 수 없으므로 해석 단계에서 거른다.
          const bool hasMetadataModel =
            (humanEval != NULL && humanEval->requiresSGFMetadata()) || nnEval->requiresSGFMetadata();
          if(!hasMetadataModel) {
            reportErrorForId(rbase.id, "action", "human_policy requires a human SL model that uses humanSLProfile (pass -human-model, or a main model that uses humanSLProfile)");
            continue;
          }
          requestKind = AnalyzeRequestKind::HUMAN_POLICY;
        }
        else {
          reportError("'action' field must be 'query_version' or 'query_models' or 'clear_cache' or 'terminate' or 'terminate_all' or 'final_score' or 'alive' or 'showboard' or 'human_policy'");
        }

        if(requestKind == AnalyzeRequestKind::ANALYSIS)
          continue;
      }

      //Defaults
      rbase.kind = requestKind;
      rbase.params = defaultParams;
      rbase.perspective = defaultPerspective;
      rbase.analysisPVLen = analysisPVLen;
      rbase.includeOwnership = false;
      rbase.includeOwnershipStdev = false;
      rbase.includeMovesOwnership = false;
      rbase.includeMovesOwnershipStdev = false;
      rbase.includePolicy = false;
      rbase.includePVVisits = false;
      rbase.includeNoResultValue = false;
      rbase.includePatterns = false;
      rbase.includeAlive = false;
      rbase.includeBoard = false;
      rbase.includeAliveBoard = false;
      rbase.includeFinalScore = false;
      rbase.patternsSuppressedByRulesSubstitution = false;
      rbase.reportDuringSearch = false;
      rbase.reportDuringSearchEvery = 1e30;
      rbase.firstReportDuringSearchAfter = 1e30;
      rbase.priority = 0;
      rbase.avoidMoveUntilByLocBlack.clear();
      rbase.avoidMoveUntilByLocWhite.clear();
      rbase.includeMovesBlack.clear();
      rbase.includeMovesWhite.clear();
      rbase.includeMovesPerTurn.clear();
      rbase.includeAllMoves = false;
      rbase.humanSLProfileNames.clear();
      rbase.humanSLProfiles.clear();

      if(requestKind == AnalyzeRequestKind::HUMAN_POLICY) {
        // 초기화되지 않은 프로필이 평가기까지 가면 프로세스가 종료되므로 여기서 모두 검증한다.
        static const string profilesError =
          "Must be an array of 1 to " + Global::uint64ToString(HUMAN_POLICY_MAX_PROFILES) + " humanSL profile name strings";
        auto profilesIt = input.find("humanSLProfiles");
        if(profilesIt == input.end() || !profilesIt->is_array() || profilesIt->size() < 1 || profilesIt->size() > HUMAN_POLICY_MAX_PROFILES) {
          reportErrorForId(rbase.id, "humanSLProfiles", profilesError);
          continue;
        }
        bool profilesOk = true;
        std::set<string> seenProfiles;
        for(const json& elt: *profilesIt) {
          if(!elt.is_string()) {
            reportErrorForId(rbase.id, "humanSLProfiles", profilesError);
            profilesOk = false;
            break;
          }
          const string name = elt.get<string>();
          SGFMetadata meta;
          try {
            meta = SGFMetadata::getProfile(name);
          }
          catch(const StringError& e) {
            reportErrorForId(rbase.id, "humanSLProfiles", e.what());
            profilesOk = false;
            break;
          }
          if(!meta.initialized) {
            reportErrorForId(rbase.id, "humanSLProfiles", "Profile name must not be empty: \"" + name + "\"");
            profilesOk = false;
            break;
          }
          if(!seenProfiles.insert(name).second) {
            reportErrorForId(rbase.id, "humanSLProfiles", "Duplicate humanSL profile: " + name);
            profilesOk = false;
            break;
          }
          rbase.humanSLProfileNames.push_back(name);
          rbase.humanSLProfiles.push_back(meta);
        }
        if(!profilesOk)
          continue;
      }
      else if(input.find("humanSLProfiles") != input.end()) {
        reportWarningForId(rbase.id, "humanSLProfiles", "Only used by action human_policy, ignoring");
      }

      auto parseInteger = [&rbase,&reportErrorForId](const json& dict, const char* field, int64_t& buf, int64_t min, int64_t max, const char* errorMessage) {
        try {
          if(!dict[field].is_number_integer()) {
            reportErrorForId(rbase.id, field, errorMessage);
            return false;
          }
          int64_t x = dict[field].get<int64_t>();
          if(x < min || x > max) {
            reportErrorForId(rbase.id, field, errorMessage);
            return false;
          }
          buf = x;
          return true;
        }
        catch(nlohmann::detail::exception& e) {
          (void)e;
          reportErrorForId(rbase.id, field, errorMessage);
          return false;
        }
      };

      auto parseDouble = [&rbase,&reportErrorForId](const json& dict, const char* field, double& buf, double min, double max, const char* errorMessage) {
        try {
          if(!dict[field].is_number()) {
            reportErrorForId(rbase.id, field, errorMessage);
            return false;
          }
          double x = dict[field].get<double>();
          if(!isfinite(x) || x < min || x > max) {
            reportErrorForId(rbase.id, field, errorMessage);
            return false;
          }
          buf = x;
          return true;
        }
        catch(nlohmann::detail::exception& e) {
          (void)e;
          reportErrorForId(rbase.id, field, errorMessage);
          return false;
        }
      };

      auto parseBoolean = [&rbase,&reportErrorForId](const json& dict, const char* field, bool& buf, const char* errorMessage) {
        try {
          if(!dict[field].is_boolean()) {
            reportErrorForId(rbase.id, field, errorMessage);
            return false;
          }
          buf = dict[field].get<bool>();
          return true;
        }
        catch(nlohmann::detail::exception& e) {
          (void)e;
          reportErrorForId(rbase.id, field, errorMessage);
          return false;
        }
      };

      auto parsePlayer = [&rbase,&reportErrorForId](const json& dict, const char* field, Player& buf) {
        buf = C_EMPTY;
        try {
          string s = dict[field].get<string>();
          PlayerIO::tryParsePlayer(s,buf);
        }
        catch(nlohmann::detail::exception&) {}
        if(buf != P_BLACK && buf != P_WHITE) {
          reportErrorForId(rbase.id, field, "Must be \"b\" or \"w\"");
          return false;
        }
        return true;
      };

      int boardXSize;
      int boardYSize;
      {
        int64_t xBuf;
        int64_t yBuf;
        static const string boardSizeError = string("Must provide an integer from 2 to ") + Global::intToString(Board::MAX_LEN);
        if(input.find("boardXSize") == input.end()) {
          reportErrorForId(rbase.id, "boardXSize", boardSizeError.c_str());
          continue;
        }
        if(input.find("boardYSize") == input.end()) {
          reportErrorForId(rbase.id, "boardYSize", boardSizeError.c_str());
          continue;
        }
        if(!parseInteger(input, "boardXSize", xBuf, 2, Board::MAX_LEN, boardSizeError.c_str())) {
          continue;
        }
        if(!parseInteger(input, "boardYSize", yBuf, 2, Board::MAX_LEN, boardSizeError.c_str())) {
          continue;
        }
        boardXSize = (int)xBuf;
        boardYSize = (int)yBuf;
      }

      auto parseBoardLocs = [boardXSize,boardYSize,&rbase,&reportErrorForId](const json& dict, const char* field, vector<Loc>& buf, bool allowPass) {
        buf.clear();
        if(!dict[field].is_array()) {
          reportErrorForId(rbase.id, field, "Must be an array of GTP board vertices");
          return false;
        }
        for(auto& elt : dict[field]) {
          string s;
          try {
            s = elt.get<string>();
          }
          catch(nlohmann::detail::exception& e) {
            (void)e;
            reportErrorForId(rbase.id, field, "Must be an array of GTP board vertices");
            return false;
          }

          Loc loc;
          if(!Location::tryOfString(s, boardXSize, boardYSize, loc) ||
             (!allowPass && loc == Board::PASS_LOC) ||
             (loc == Board::NULL_LOC)) {
            reportErrorForId(rbase.id, field, "Could not parse board location: " + s);
            return false;
          }
          buf.push_back(loc);
        }
        return true;
      };

      auto parseBoardMoves = [boardXSize,boardYSize,&rbase,&reportErrorForId](const json& dict, const char* field, vector<Move>& buf, bool allowPass) {
        buf.clear();
        if(!dict[field].is_array()) {
          reportErrorForId(rbase.id, field, "Must be an array of pairs of the form: [\"b\" or \"w\", GTP board vertex]");
          return false;
        }
        for(auto& elt : dict[field]) {
          if(!elt.is_array() || elt.size() != 2) {
            reportErrorForId(rbase.id, field, "Must be an array of pairs of the form: [\"b\" or \"w\", GTP board vertex]");
            return false;
          }

          string s0;
          string s1;
          try {
            s0 = elt[0].get<string>();
            s1 = elt[1].get<string>();
          }
          catch(nlohmann::detail::exception& e) {
            (void)e;
            reportErrorForId(rbase.id, field, "Must be an array of pairs of the form: [\"b\" or \"w\", GTP board vertex]");
            return false;
          }

          Player pla;
          if(!PlayerIO::tryParsePlayer(s0,pla)) {
            reportErrorForId(rbase.id, field, "Could not parse player: " + s0);
            return false;
          }

          Loc loc;
          if(!Location::tryOfString(s1, boardXSize, boardYSize, loc) ||
             (!allowPass && loc == Board::PASS_LOC) ||
             (loc == Board::NULL_LOC)) {
            reportErrorForId(rbase.id, field, "Could not parse board location: " + s1);
            return false;
          }
          buf.emplace_back(loc,pla);
        }
        return true;
      };

      vector<Move> placements;
      if(input.find("initialStones") != input.end()) {
        if(!parseBoardMoves(input, "initialStones", placements, false))
          continue;
      }
      vector<Move> moveHistory;
      if(input.find("moves") != input.end()) {
        if(!parseBoardMoves(input, "moves", moveHistory, true))
          continue;
      }
      else {
        reportErrorForId(rbase.id, "moves", "Must specify an array of [player,location] pairs");
        continue;
      }
      Player initialPlayer = C_EMPTY;
      if(input.find("initialPlayer") != input.end()) {
        bool suc = parsePlayer(input, "initialPlayer", initialPlayer);
        if(!suc)
          continue;
      }

      vector<bool> shouldAnalyze(moveHistory.size()+1,false);
      if(input.find("analyzeTurns") != input.end()) {
        vector<int> analyzeTurns;
        try {
          analyzeTurns = input["analyzeTurns"].get<vector<int> >();
        }
        catch(nlohmann::detail::exception&) {
          reportErrorForId(rbase.id, "analyzeTurns", "Must specify an array of integers indicating turns to analyze");
          continue;
        }

        bool failed = false;
        for(int i = 0; i<analyzeTurns.size(); i++) {
          int turnNumber = analyzeTurns[i];
          if(turnNumber < 0 || turnNumber >= shouldAnalyze.size()) {
            reportErrorForId(rbase.id, "analyzeTurns", "Invalid turn number: " + Global::intToString(turnNumber));
            failed = true;
            break;
          }
          shouldAnalyze[turnNumber] = true;
        }
        if(failed)
          continue;
      }
      else {
        shouldAnalyze[shouldAnalyze.size()-1] = true;
      }

      std::map<int,int64_t> priorities;
      if(input.find("priorities") != input.end()) {
        vector<int64_t> prioritiesVec;
        try {
          prioritiesVec = input["priorities"].get<vector<int64_t> >();
        }
        catch(nlohmann::detail::exception&) {
          reportErrorForId(rbase.id, "priorities", "Must specify an array of integers indicating priorities");
          continue;
        }
        if(input.find("analyzeTurns") == input.end()) {
          reportErrorForId(rbase.id, "priorities", "Can only specify when also specifying analyzeTurns");
          continue;
        }
        vector<int> analyzeTurns = input["analyzeTurns"].get<vector<int> >();
        if(prioritiesVec.size() != analyzeTurns.size()) {
          reportErrorForId(rbase.id, "priorities", "Must be of matching length to analyzeTurns");
          continue;
        }

        bool failed = false;
        for(int i = 0; i<prioritiesVec.size(); i++) {
          int64_t priority = prioritiesVec[i];
          if(priority < -0x3FFFffffFFFFffffLL || priority > 0x3FFFffffFFFFffffLL) {
            reportErrorForId(rbase.id, "priorities", "Invalid priority: " + Global::int64ToString(priority));
            failed = true;
            break;
          }
          priorities[analyzeTurns[i]] = priority;
        }
        if(failed) {
          priorities.clear();
          continue;
        }
      }


      Rules rules;
      if(input.find("rules") != input.end()) {
        if(input["rules"].is_string()) {
          string s = input["rules"].get<string>();
          if(!Rules::tryParseRules(s,rules)) {
            reportErrorForId(rbase.id, "rules", "Could not parse rules: " + s);
            continue;
          }
        }
        else if(input["rules"].is_object()) {
          string s = input["rules"].dump();
          if(!Rules::tryParseRules(s,rules)) {
            reportErrorForId(rbase.id, "rules", "Could not parse rules: " + s);
            continue;
          }
        }
        else {
          reportErrorForId(rbase.id, "rules", "Must specify rules string, such as \"chinese\" or \"tromp-taylor\", or a JSON object with detailed rules parameters.");
          continue;
        }
      }
      else {
        reportErrorForId(rbase.id, "rules", "Must specify rules string, such as \"chinese\" or \"tromp-taylor\", or a JSON object with detailed rules parameters.");
        continue;
      }

      if(input.find("komi") != input.end()) {
        double komi;
        static_assert(Rules::MIN_USER_KOMI == -400.0f, "");
        static_assert(Rules::MAX_USER_KOMI == 400.0f, "");
        const char* msg = "Must be a integer or half-integer from -400.0 to 400.0";
        bool suc = parseDouble(input, "komi", komi, Rules::MIN_USER_KOMI, Rules::MAX_USER_KOMI, msg);
        if(!suc)
          continue;
        rules.komi = (float)komi;
        if(!Rules::komiIsIntOrHalfInt(rules.komi)) {
          reportErrorForId(rbase.id, "komi", msg);
          continue;
        }
      }

      if(input.find("whiteHandicapBonus") != input.end()) {
        if(!input["whiteHandicapBonus"].is_string()) {
          reportErrorForId(rbase.id, "whiteHandicapBonus", "Must be a string");
          continue;
        }
        string s = input["whiteHandicapBonus"].get<string>();
        try {
          int whiteHandicapBonusRule = Rules::parseWhiteHandicapBonusRule(s);
          rules.whiteHandicapBonusRule = whiteHandicapBonusRule;
        }
        catch(const StringError& err) {
          reportErrorForId(rbase.id, "whiteHandicapBonus", err.what());
          continue;
        }
      }

      if(input.find("overrideSettings") != input.end()) {
        json settings = input["overrideSettings"];
        if(!settings.is_object()) {
          reportErrorForId(rbase.id, "overrideSettings", "Must be an object");
          continue;
        }
        std::map<string,string> overrideSettings;
        for(auto it = settings.begin(); it != settings.end(); ++it) {
          overrideSettings[it.key()] = it.value().is_string() ? it.value().get<string>(): it.value().dump(); // always convert to string
        }

        // Reload settings to allow overrides
        if(!overrideSettings.empty()) {
          try {
            ConfigParser localCfg(cfg);
            //Ignore any unused keys in the ORIGINAL config
            localCfg.markAllKeysUsedWithPrefix("");
            localCfg.overrideKeys(overrideSettings);
            loadParams(localCfg, rbase.params, rbase.perspective, defaultPerspective);
            SearchParams::failIfParamsDifferOnUnchangeableParameter(defaultParams,rbase.params);
            //Soft failure on unused override keys newly present in the config
            vector<string> unusedKeys = localCfg.unusedKeys();
            if(unusedKeys.size() > 0) {
              reportWarningForId(rbase.id, "overrideSettings", string("Unknown config params: ") + Global::concat(unusedKeys,","));
            }
            ostringstream out;
            if(Setup::maybeWarnHumanSLParams(rbase.params,nnEval,humanEval,out,NULL)) {
              throw StringError(out.str());
            }
          }
          catch(const StringError& exception) {
            reportErrorForId(rbase.id, "overrideSettings", string("Could not set settings: ") + exception.what());
            continue;
          }
        }
      }

      if(input.find("maxVisits") != input.end()) {
        bool suc = parseInteger(input, "maxVisits", rbase.params.maxVisits, 1, (int64_t)1 << 50, "Must be an integer from 1 to 2^50");
        if(!suc)
          continue;
      }
      if(input.find("includeAllMoves") != input.end()) {
        bool suc = parseBoolean(input, "includeAllMoves", rbase.includeAllMoves, "Must be a boolean");
        if(!suc)
          continue;
      }
      if(input.find("includeMovesMinVisits") != input.end()) {
        bool suc = parseInteger(
          input,
          "includeMovesMinVisits",
          rbase.params.includeMovesMinVisits,
          1,
          (int64_t)1 << 50,
          "Must be an integer from 1 to 2^50"
        );
        if(!suc)
          continue;
      }

      if(input.find("analysisPVLen") != input.end()) {
        int64_t buf;
        bool suc = parseInteger(input, "analysisPVLen", buf, 1, 1000, "Must be an integer from 1 to 1000");
        if(!suc)
          continue;
        rbase.analysisPVLen = (int)buf;
      }

      if(input.find("rootFpuReductionMax") != input.end()) {
        bool suc = parseDouble(input, "rootFpuReductionMax", rbase.params.rootFpuReductionMax, 0.0, 2.0, "Must be a number from 0.0 to 2.0");
        if(!suc)
          continue;
      }
      if(input.find("rootPolicyTemperature") != input.end()) {
        bool suc = parseDouble(input, "rootPolicyTemperature", rbase.params.rootPolicyTemperature, 0.01, 100.0, "Must be a number from 0.01 to 100.0");
        if(!suc)
          continue;
        rbase.params.rootPolicyTemperatureEarly = rbase.params.rootPolicyTemperature;
      }
      if(input.find("includeMovesOwnership") != input.end()) {
        bool suc = parseBoolean(input, "includeMovesOwnership", rbase.includeMovesOwnership, "Must be a boolean");
        if(!suc)
          continue;
      }
      if(input.find("includeMovesOwnershipStdev") != input.end()) {
        bool suc = parseBoolean(input, "includeMovesOwnershipStdev", rbase.includeMovesOwnershipStdev, "Must be a boolean");
        if(!suc)
          continue;
      }
      if(input.find("includeOwnership") != input.end()) {
        bool suc = parseBoolean(input, "includeOwnership", rbase.includeOwnership, "Must be a boolean");
        if(!suc)
          continue;
      }
      if(input.find("includeOwnershipStdev") != input.end()) {
        bool suc = parseBoolean(input, "includeOwnershipStdev", rbase.includeOwnershipStdev, "Must be a boolean");
        if(!suc)
          continue;
      }
      if(input.find("includePatterns") != input.end()) {
        bool suc = parseBoolean(input, "includePatterns", rbase.includePatterns, "Must be a boolean");
        if(!suc)
          continue;
      }
      if(input.find("includeAlive") != input.end()) {
        bool suc = parseBoolean(input, "includeAlive", rbase.includeAlive, "Must be a boolean");
        if(!suc)
          continue;
      }
      if(input.find("includeBoard") != input.end()) {
        bool suc = parseBoolean(input, "includeBoard", rbase.includeBoard, "Must be a boolean");
        if(!suc)
          continue;
      }
      if(input.find("includeAliveBoard") != input.end()) {
        bool suc = parseBoolean(input, "includeAliveBoard", rbase.includeAliveBoard, "Must be a boolean");
        if(!suc)
          continue;
      }
      if(input.find("includeFinalScore") != input.end()) {
        bool suc = parseBoolean(input, "includeFinalScore", rbase.includeFinalScore, "Must be a boolean");
        if(!suc)
          continue;
      }
      if(input.find("includePolicy") != input.end()) {
        bool suc = parseBoolean(input, "includePolicy", rbase.includePolicy, "Must be a boolean");
        if(!suc)
          continue;
      }
      if(input.find("includePVVisits") != input.end()) {
        bool suc = parseBoolean(input, "includePVVisits", rbase.includePVVisits, "Must be a boolean");
        if(!suc)
          continue;
      }
      if(input.find("includeNoResultValue") != input.end()) {
        bool suc = parseBoolean(input, "includeNoResultValue", rbase.includeNoResultValue, "Must be a boolean");
        if(!suc)
          continue;
      }
      if(input.find("reportDuringSearchEvery") != input.end()) {
        bool suc = parseDouble(input, "reportDuringSearchEvery", rbase.reportDuringSearchEvery, 0.001, 1000000.0, "Must be number of seconds from 0.001 to 1000000.0");
        if(!suc)
          continue;
        rbase.reportDuringSearch = true;
        rbase.firstReportDuringSearchAfter = rbase.reportDuringSearchEvery;
      }
      if(input.find("firstReportDuringSearchAfter") != input.end()) {
        bool suc = parseDouble(input, "firstReportDuringSearchAfter", rbase.firstReportDuringSearchAfter, 0.001, 1000000.0, "Must be number of seconds from 0.001 to 1000000.0");
        if(!suc)
          continue;
        rbase.reportDuringSearch = true;
      }
      if(input.find("priority") != input.end()) {
        if(input.find("priorities") != input.end()) {
          reportErrorForId(rbase.id, "priority", "Cannot specify both priority and priorities");
          continue;
        }
        int64_t buf;
        bool suc = parseInteger(input, "priority", buf, -0x3FFFffffFFFFffffLL,0x3FFFffffFFFFffffLL, "Must be a number between -2^62 and 2^62");
        if(!suc)
          continue;
        rbase.priority = buf;
      }

      bool hasAllowMoves = input.find("allowMoves") != input.end();
      bool hasAvoidMoves = input.find("avoidMoves") != input.end();
      if(rbase.includeAllMoves) {
        if(input.find("includeMoves") != input.end()) {
          reportErrorForId(rbase.id, "includeAllMoves", "Cannot specify both includeAllMoves and includeMoves");
          continue;
        }
        if(hasAllowMoves) {
          reportErrorForId(rbase.id, "includeAllMoves", "Cannot specify both includeAllMoves and allowMoves");
          continue;
        }
        if(hasAvoidMoves) {
          reportErrorForId(rbase.id, "includeAllMoves", "Cannot specify both includeAllMoves and avoidMoves");
          continue;
        }
      }
      if(hasAllowMoves || hasAvoidMoves) {
        if(hasAllowMoves && hasAvoidMoves) {
          reportErrorForId(rbase.id, "allowMoves", string("Cannot specify both allowMoves and avoidMoves"));
          continue;
        }
        string field = hasAllowMoves ? "allowMoves" : "avoidMoves";
        json& avoidParamsList = input[field];
        if(!avoidParamsList.is_array()) {
          reportErrorForId(rbase.id, field, string("Must be a list of dicts with subfields 'player', 'moves', 'untilDepth'"));
          continue;
        }
        if(hasAllowMoves && avoidParamsList.size() > 2) {
          reportErrorForId(rbase.id, field, string("Currently allowMoves only allows at most one entry per player"));
          continue;
        }

        bool failed = false;
        bool gotAllowMovesBlack = false;
        bool gotAllowMovesWhite = false;
        for(size_t i = 0; i<avoidParamsList.size(); i++) {
          json& avoidParams = avoidParamsList[i];
          if(avoidParams.find("moves") == avoidParams.end() ||
             avoidParams.find("untilDepth") == avoidParams.end() ||
             avoidParams.find("player") == avoidParams.end()) {
            reportErrorForId(rbase.id, field, string("Must be a list of dicts with subfields 'player', 'moves', 'untilDepth'"));
            failed = true;
            break;
          }

          Player avoidPla;
          vector<Loc> parsedLocs;
          int64_t untilDepth;
          bool suc;
          suc = parsePlayer(avoidParams, "player", avoidPla);
          if(!suc) { failed = true; break; }
          suc = parseBoardLocs(avoidParams, "moves", parsedLocs, true);
          if(!suc) { failed = true; break; }
          suc = parseInteger(avoidParams, "untilDepth", untilDepth, 1, 1000000000, "Must be a positive integer");
          if(!suc) { failed = true; break; }

          //For allowMoves, at most one entry per player is permitted. Two entries for the same player would be
          //ambiguous/incorrect since the std::fill below for the second entry would wipe out the first entry's allowed locs.
          //Two entries for different players are fine since they write to separate per-player vectors.
          if(hasAllowMoves) {
            bool& gotAllowMoves = avoidPla == P_BLACK ? gotAllowMovesBlack : gotAllowMovesWhite;
            if(gotAllowMoves) {
              reportErrorForId(rbase.id, field, string("Cannot specify allowMoves more than once for the same player"));
              failed = true; break;
            }
            gotAllowMoves = true;
          }

          vector<int>& avoidMoveUntilByLoc = avoidPla == P_BLACK ? rbase.avoidMoveUntilByLocBlack : rbase.avoidMoveUntilByLocWhite;
          avoidMoveUntilByLoc.resize(Board::MAX_ARR_SIZE);
          if(hasAllowMoves) {
            std::fill(avoidMoveUntilByLoc.begin(),avoidMoveUntilByLoc.end(),(int)untilDepth);
            for(Loc loc: parsedLocs) {
              avoidMoveUntilByLoc[loc] = 0;
            }
          }
          else {
            for(Loc loc: parsedLocs) {
              avoidMoveUntilByLoc[loc] = (int)untilDepth;
            }
          }
        }
        if(failed)
          continue;
      }

      if(input.find("includeMoves") != input.end()) {
        json& includeParamsList = input["includeMoves"];
        if(!includeParamsList.is_array()) {
          reportErrorForId(rbase.id, "includeMoves", "Must be a list of dicts with subfields 'turnNumber', 'player', 'moves'");
          continue;
        }

        bool failed = false;
        for(size_t i = 0; i<includeParamsList.size(); i++) {
          json& includeParams = includeParamsList[i];
          if(!includeParams.is_object() ||
             includeParams.find("moves") == includeParams.end() ||
             includeParams.find("turnNumber") == includeParams.end() ||
             includeParams.find("player") == includeParams.end()) {
            reportErrorForId(rbase.id, "includeMoves", "Must be a list of dicts with subfields 'turnNumber', 'player', 'moves'");
            failed = true;
            break;
          }

          int64_t turnNumberBuf;
          Player includePla;
          vector<Loc> parsedLocs;
          bool suc;
          suc = parseInteger(
            includeParams,
            "turnNumber",
            turnNumberBuf,
            0,
            (int64_t)moveHistory.size(),
            "turnNumber must be an integer from 0 to the number of moves"
          );
          if(!suc) { failed = true; break; }
          suc = parsePlayer(includeParams, "player", includePla);
          if(!suc) { failed = true; break; }
          suc = parseBoardLocs(includeParams, "moves", parsedLocs, true);
          if(!suc) { failed = true; break; }

          IncludeMoveEntry entry;
          entry.player = includePla;
          entry.moves = parsedLocs;
          rbase.includeMovesPerTurn[(int)turnNumberBuf].push_back(entry);
        }
        if(failed)
          continue;
      }


      Board board(boardXSize,boardYSize);
      for(int i = 0; i<placements.size(); i++) {
        board.setStone(placements[i].loc,placements[i].pla);
      }

      if(initialPlayer == C_EMPTY) {
        if(moveHistory.size() > 0)
          initialPlayer = moveHistory[0].pla;
        else
          initialPlayer = BoardHistory::numHandicapStonesOnBoard(board) > 0 ? P_WHITE : P_BLACK;
      }

      bool rulesWereSupported;
      Rules supportedRules = nnEval->getSupportedRules(rules,rulesWereSupported);
      if(!rulesWereSupported) {
        ostringstream out;
        out << "Rules " << rules << " not supported by neural net, using " << supportedRules << " instead";
        reportWarningForId(rbase.id, "rules", out.str());
        if(rbase.includePatterns) {
          reportWarningForId(
            rbase.id,
            "patterns",
            "RULES_SUBSTITUTED requestedRules=" + rules.toJsonStringNoKomi() +
            " rulesUsed=" + supportedRules.toJsonStringNoKomi() +
            " patternsSuppressed=true"
          );
          rbase.patternsSuppressedByRulesSubstitution = true;
        }
        rules = supportedRules;
      }

      Player nextPla = initialPlayer;
      //Keep this request's history consistent with the BoardHistoryModes that the search
      //for this request will resolve to. (The search would re-stamp its own copy anyway, but this keeps
      //any adjudication done during request setup/replay consistent with them.)
      BoardHistory hist(board,nextPla,rules,0,Search::resolveHistoryModes(rbase.params, nnEval));
      hist.setAssumeMultipleStartingBlackMovesAreHandicap(assumeMultipleStartingBlackMovesAreHandicap);

      if(warnUnusedFields) {
        for (auto it = input.begin(); it != input.end(); ++it) {
          if(expectedKeys.find(it.key()) == expectedKeys.end())
            reportWarningForId(rbase.id, it.key(), "Unexpected or unused field, do you have a typo? (set warnUnusedFields=false in the config to disable this warning)");
        }
      }

      //Build and enqueue requests
      vector<AnalyzeRequest*> newRequests;
      bool foundIllegalMove =  false;
      for(int turnNumber = 0; turnNumber <= moveHistory.size(); turnNumber++) {
        if(shouldAnalyze[turnNumber]) {
          int64_t priority = rbase.priority;
          if(priorities.size() > 0) {
            testAssert(priorities.size() > newRequests.size());
            testAssert(priorities.find(turnNumber) != priorities.end());
            priority = priorities[turnNumber];
          }

          AnalyzeRequest* newRequest = new AnalyzeRequest();
          newRequest->internalId = internalIdCounter++;
          newRequest->kind = rbase.kind;
          newRequest->id = rbase.id;
          newRequest->turnNumber = turnNumber;
          newRequest->board = board;
          newRequest->hist = hist;
          newRequest->nextPla = nextPla;
          newRequest->params = rbase.params;
          newRequest->perspective = rbase.perspective;
          newRequest->analysisPVLen = rbase.analysisPVLen;
          newRequest->includeOwnership = rbase.includeOwnership;
          newRequest->includeOwnershipStdev = rbase.includeOwnershipStdev;
          newRequest->includeMovesOwnership = rbase.includeMovesOwnership;
          newRequest->includeMovesOwnershipStdev = rbase.includeMovesOwnershipStdev;
          newRequest->includePolicy = rbase.includePolicy;
          newRequest->includePVVisits = rbase.includePVVisits;
          newRequest->includeNoResultValue = rbase.includeNoResultValue;
          newRequest->includePatterns = rbase.includePatterns;
          newRequest->includeAlive = rbase.includeAlive;
          newRequest->includeBoard = rbase.includeBoard;
          newRequest->includeAliveBoard = rbase.includeAliveBoard;
          newRequest->includeFinalScore = rbase.includeFinalScore;
          newRequest->patternsSuppressedByRulesSubstitution =
            rbase.patternsSuppressedByRulesSubstitution;
          newRequest->reportDuringSearch = rbase.reportDuringSearch;
          newRequest->reportDuringSearchEvery = rbase.reportDuringSearchEvery;
          newRequest->firstReportDuringSearchAfter = rbase.firstReportDuringSearchAfter;
          newRequest->priority = priority;
          newRequest->avoidMoveUntilByLocBlack = rbase.avoidMoveUntilByLocBlack;
          newRequest->avoidMoveUntilByLocWhite = rbase.avoidMoveUntilByLocWhite;
          newRequest->includeMovesBlack.clear();
          newRequest->includeMovesWhite.clear();
          newRequest->includeAllMoves = rbase.includeAllMoves;
          newRequest->humanSLProfileNames = rbase.humanSLProfileNames;
          newRequest->humanSLProfiles = rbase.humanSLProfiles;
          auto includeMovesIt = rbase.includeMovesPerTurn.find(turnNumber);
          if(includeMovesIt != rbase.includeMovesPerTurn.end()) {
            for(const IncludeMoveEntry& entry: includeMovesIt->second) {
              if(entry.player != nextPla) {
                reportWarningForId(
                  rbase.id,
                  "includeMoves",
                  "Turn " + Global::intToString(turnNumber) +
                  " expects player " + PlayerIO::playerToString(nextPla) +
                  " but includeMoves specified " + PlayerIO::playerToString(entry.player) +
                  ", ignoring those moves"
                );
                continue;
              }
              vector<Loc>& includeMoves = nextPla == P_BLACK ? newRequest->includeMovesBlack : newRequest->includeMovesWhite;
              appendUniqueLocs(includeMoves, entry.moves);
            }
          }
          newRequest->status.store(AnalyzeRequest::STATUS_IN_QUEUE,std::memory_order_release);
          newRequests.push_back(newRequest);
        }
        if(turnNumber >= moveHistory.size())
          break;

        Player movePla = moveHistory[turnNumber].pla;
        Loc moveLoc = moveHistory[turnNumber].loc;
        if(movePla != nextPla) {
          board.clearSimpleKoLoc();
          hist.clear(board,movePla,rules,hist.encorePhase);
          hist.setAssumeMultipleStartingBlackMovesAreHandicap(assumeMultipleStartingBlackMovesAreHandicap);
        }

        bool suc = hist.makeBoardMoveTolerant(board,moveLoc,movePla,preventEncore);
        if(!suc) {
          reportErrorForId(rbase.id, "moves", "Illegal move " + Global::intToString(turnNumber) + ": " + Location::toString(moveLoc,board));
          foundIllegalMove = true;
          break;
        }
        nextPla = getOpp(movePla);
      }

      if(foundIllegalMove) {
        for(int i = 0; i<newRequests.size(); i++)
          delete newRequests[i];
        newRequests.clear();
        continue;
      }

      if(requestKind == AnalyzeRequestKind::SHOWBOARD) {
        for(AnalyzeRequest* request: newRequests) {
          pushToWrite(new string(showboardToJson(
            request->id,request->turnNumber,request->board,request->hist,request->nextPla
          ).dump()));
          delete request;
        }
        newRequests.clear();
        continue;
      }

      //Add all requests to open requests
      {
        std::lock_guard<std::mutex> lock(openRequestsMutex);
        for(int i = 0; i<newRequests.size(); i++) {
          openRequests[newRequests[i]->internalId] = newRequests[i];
        }
      }
      //Push into queue for processing
      for(int i = 0; i<newRequests.size(); i++) {
        //Compare first by user-provided priority, and next breaks ties by preferring earlier requests.
        std::pair<int64_t,int64_t> priorityKey = std::make_pair(newRequests[i]->priority, -numRequestsSoFar);
        bool suc = toAnalyzeQueue.forcePush( std::make_pair(priorityKey, newRequests[i]) );
        testAssert(suc);
        numRequestsSoFar++;
      }
      newRequests.clear();
    }
  };

  //If request loop raises an exception, we need to log here BEFORE destructing main context, because in some cases
  //gameThreads[i].join() will abort without useful exception due to thread not being joinable,
  //hiding the real exception.
  Logger::logThreadUncaught("request loop", &logger, requestLoop);

  if(quitWithoutWaiting) {
    //Making this readOnly will halt futher output that isn't already queued and signal the write loop thread to terminate.
    toWriteQueue.setReadOnly();
    //Making this readOnly should signal the analysis loop threads to terminate once they have nothing left.
    toAnalyzeQueue.setReadOnly();
    //Interrupt any searches going on to help the analysis threads realize to terminate faster.
    for(int i = 0; i<bots.size(); i++)
      bots[i]->stopWithoutWait();
    for(int i = 0; i<bots.size(); i++)
      bots[i]->setKilled();
    for(int i = 0; i<threads.size(); i++)
      threads[i].join();
    write_thread.join();
  }
  else {
    //Making this readOnly should signal the analysis loop threads to terminate once they have nothing left.
    toAnalyzeQueue.setReadOnly();
    //Wait patiently for everything to finish
    for(int i = 0; i<threads.size(); i++)
      threads[i].join();
    //Signal the write loop thread to terminate
    toWriteQueue.setReadOnly();
    write_thread.join();
  }

  for(int i = 0; i<bots.size(); i++)
    delete bots[i];

  logger.write(nnEval->getModelFileName());
  logger.write("NN rows: " + Global::int64ToString(nnEval->numRowsProcessed()));
  logger.write("NN batches: " + Global::int64ToString(nnEval->numBatchesProcessed()));
  logger.write("NN avg batch size: " + Global::doubleToString(nnEval->averageProcessedBatchSize()));
  if(logSearchInfo)
    logger.write("NN owner map rows: " + Global::uint64ToString(nnEval->numOwnerMapRowsRequested()));
  if(humanEval != NULL) {
    logger.write(humanEval->getModelFileName());
    logger.write("NN rows: " + Global::int64ToString(humanEval->numRowsProcessed()));
    logger.write("NN batches: " + Global::int64ToString(humanEval->numBatchesProcessed()));
    logger.write("NN avg batch size: " + Global::doubleToString(humanEval->averageProcessedBatchSize()));
  }
  delete nnEval;
  delete humanEval;
  NeuralNet::globalCleanup();
  ScoreValue::freeTables();
  logger.write("All cleaned up, quitting");
  return 0;
}
