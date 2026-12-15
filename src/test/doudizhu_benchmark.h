#ifndef TEST_DOUDIZHU_BENCHMARK_H
#define TEST_DOUDIZHU_BENCHMARK_H

#include <game/server/doudizhu/bot.h>

#include <cstdint>
#include <string>
#include <vector>

namespace doudizhu_benchmark
{
using doudizhu::CBotSearchSettings;
using doudizhu::EBotLevel;

// Decisions of one level within completed hands, aggregated from the decision
// record returned by ChooseBotAction. Basic decisions never enter the search,
// so their search fields stay zero; only PLAYING decisions are search decisions.
struct SLevelMetrics
{
	int m_Decisions = 0;
	int m_PlayDecisions = 0;
	int m_UsedSearch = 0;
	int m_FellBack = 0;
	long long m_TotalNodes = 0;
	int m_MaxDecisionNodes = 0;
	long long m_TotalWorlds = 0;
	long long m_TotalRejectedWorlds = 0;
	int m_MaxDecisionCandidates = 0;
	long long m_TotalCandidates = 0;
	long long m_TotalSimulations = 0;
	int m_MaxDecisionDepth = 0;
	long long m_SearchTruncations = 0;
	// Sum of Decision.m_Coverage over coverage samples. Reporting code divides
	// once by m_CoverageSamples to obtain the mean in [0, 1]. Keeping the raw
	// sum avoids losing precision while merging hands and deployments.
	double m_MeanSearchCoverage = 0.0;
	long long m_CoverageSamples = 0;
	double m_Ms = 0.0;
	double m_PlayMs = 0.0;
	std::vector<double> m_aPlayLatencyMs;
};

// Weighted mean coverage in [0, 1] from the raw sum and sample count.
double MeanSearchCoverage(const SLevelMetrics &Metrics);

// One hand played by one deployment. The levels are stored per seat so the hand
// documents what was actually run.
struct SHandOutcome
{
	bool m_Complete = false;
	bool m_InitializeFailed = false;
	bool m_GuardExhausted = false;
	bool m_InvalidSettle = false;
	int m_FailedActions = 0;
	int m_LandlordSeat = -1;
	bool m_LandlordWon = false;
	int m_aDelta[doudizhu::MAX_SEATS] = {};
	int m_aDoubles[doudizhu::MAX_SEATS] = {};
	int m_aBidValue[doudizhu::MAX_SEATS] = {-1, -1, -1};
	int m_aRobs[doudizhu::MAX_SEATS] = {};
	int m_aReveals[doudizhu::MAX_SEATS] = {};
	int m_PotMultiplier = 1;
	int m_aLevel[doudizhu::MAX_SEATS] = {};
	SLevelMetrics m_aMetrics[3];
	std::string m_Error;
};

struct SDealOutcome
{
	int m_Deal = 0;
	int m_RotatingSeat = 0;
	uint64_t m_aSeed[2] = {};
	// Index 0 = E (rotating expert), 1 = A (all advanced),
	// 2 = B (all basic). All three must complete and agree on the landlord
	// before the deal contributes to any paired statistic.
	SHandOutcome m_aHands[3];
	bool m_Usable = false;
	bool m_LandlordMismatch = false;
};

// Aggregate over the usable deals of one deployment. Camp result is the
// rotating seat's camp (landlord side or farmer side).
struct SDeploymentSummary
{
	int m_CompletedHands = 0;
	int m_UsableHands = 0;
	int m_CampWins = 0;
	// Doubles made by the rotating seat, whose level is the only one that
	// changes between deployment E and deployment A.
	int m_RotatingDoubles = 0;
	int m_RotatingLandlordHands = 0;
	int m_aRotatingBids[4] = {};
	int m_RotatingRobs = 0;
	int m_RotatingReveals = 0;
	long long m_RotatingDeltaSum = 0;
	double m_MeanDelta = 0.0;
	double m_WinRate = 0.0;
	double m_WinRateLow = 0.0;
	double m_WinRateHigh = 0.0;
};

// Paired result over one stratum (rotating seat is landlord, or is farmer) of
// the usable deals. Wins count First's camp wins and OtherWins counts Second's.
struct SStratumSummary
{
	int m_Hands = 0;
	int m_Wins = 0;
	int m_OtherWins = 0;
	int m_OnlyFirst = 0;
	int m_OnlySecond = 0;
	double m_FirstRate = 0.0;
	double m_OtherRate = 0.0;
	double m_MeanDelta = 0.0;
	double m_DeltaLow = 0.0;
	double m_DeltaHigh = 0.0;
	bool m_HasDeltaCi = false;
	double m_McnemarP = 1.0;
};

// Paired comparison of two deployments over the same usable deals.
// Delta is First minus Second at the rotating seat; win is the rotating seat's
// camp win. First and Second are deployment indices, not levels.
struct SPairSummary
{
	std::string m_Name;
	int m_Deals = 0;
	int m_FirstWins = 0;
	int m_SecondWins = 0;
	int m_OnlyFirst = 0;
	int m_OnlySecond = 0;
	int m_BothWon = 0;
	int m_BothLost = 0;
	double m_FirstRate = 0.0;
	double m_SecondRate = 0.0;
	double m_FirstRateLow = 0.0;
	double m_FirstRateHigh = 0.0;
	double m_SecondRateLow = 0.0;
	double m_SecondRateHigh = 0.0;
	long long m_FirstDeltaSum = 0;
	long long m_SecondDeltaSum = 0;
	double m_MeanDelta = 0.0;
	double m_DeltaLow = 0.0;
	double m_DeltaHigh = 0.0;
	bool m_HasDeltaCi = false;
	double m_McnemarP = 1.0;
	SStratumSummary m_Landlord;
	SStratumSummary m_Farmer;
	SStratumSummary m_SameLandlord;
	SStratumSummary m_DiffLandlord;
};

struct SLevelSummary
{
	int m_SeatHands = 0;
	int m_Doubles = 0;
	SLevelMetrics m_Metrics;
	double m_MsPerDecision = 0.0;
	double m_PlayMsPerDecision = 0.0;
	double m_PlayMsP50 = 0.0;
	double m_PlayMsP95 = 0.0;
	double m_PlayMsP99 = 0.0;
	double m_PlayMsMax = 0.0;
	// PLAYING decisions that fell back or failed to search, over PLAYING decisions.
	double m_FallbackRate = 0.0;
	// PLAYING decisions that ran the search at least once, over PLAYING decisions.
	double m_SearchRate = 0.0;
};

struct SCampaignSummary
{
	int m_RequestedDeals = 0;
	int m_Deals = 0;
	int m_Threads = 1;
	uint64_t m_Seed = 0;
	uint64_t m_aMasterSeed[2] = {};
	CBotSearchSettings m_Settings;
	int m_SeatCount = 3;
	int m_CpuCores = 0;
	bool m_DebugBuild = false;
	int m_TotalHands = 0;
	int m_CompletedHands = 0;
	int m_InitializeFailed = 0;
	int m_GuardExhausted = 0;
	int m_InvalidSettle = 0;
	int m_FailedActions = 0;
	int m_LandlordMismatch = 0;
	int m_UsableDeals = 0;
	std::string m_FirstError;
	double m_WallSeconds = 0.0;
	// Deployment 0 = E, 1 = A, 2 = B.
	SDeploymentSummary m_aDeployments[3];
	// Primary E-A, context A-B, context E-B.
	SPairSummary m_Pairs[3];
	// Indexed by static_cast<int>(EBotLevel): 0 basic, 1 advanced, 2 expert.
	SLevelSummary m_aLevels[3];
	std::vector<SDealOutcome> m_aDeals;
};

const char *DeploymentName(int Deployment);
const char *LevelName(EBotLevel Level);
const char *PairName(int Pair);
// Product server search budget: worlds=12, playouts=2, depth=24,
// candidates=10, nodes=12000. The struct defaults use 8 worlds for tests, so a
// benchmark must set the shipped values explicitly.
CBotSearchSettings ProductBenchmarkSettings();

// The level array of a deployment for a rotating seat.
void DeploymentLevels(int Deployment, int RotatingSeat, EBotLevel aLevel[doudizhu::MAX_SEATS]);
// True only for E-A, the single-seat EXPERT - ADVANCED comparison. A-B and E-B
// change more than one seat and are context deployments, not single-seat effects.
bool IsPrimaryPair(int Pair);

// Exact two sided McNemar test for paired binary outcomes, returned capped at 1.
double McNemarExact(int OnlyA, int OnlyB);
// 95% Wilson score interval for a binomial proportion.
void Wilson95(int Wins, int Total, double &Low, double &High);
// Normal approximation interval for the mean of independent deals, given the
// sum and sum of squares of the paired deltas. False when fewer than two deals.
bool MeanCI(double Sum, double SqSum, int Count, double &Mean, double &Low, double &High);

// Plays one hand with the given per-seat levels. This is the real product path:
// CBotObservation from public facts, ChooseBotAction, BotWantsToDouble, and the
// validated session wrappers. Any rejected action, exhausted guard or invalid
// settlement leaves the outcome incomplete.
SHandOutcome PlayHand(const uint64_t aSeed[2], const EBotLevel aLevel[doudizhu::MAX_SEATS],
	const CBotSearchSettings &Settings);

// Plays one deal in all three deployments sequentially and marks it usable only
// when all three complete and reach the same landlord.
SDealOutcome PlayDeal(int Deal, uint64_t SeedA, uint64_t SeedB, const CBotSearchSettings &Settings);

// Runs the full paired campaign. Deals are independent and can run on several
// threads without sharing a session or an RNG. Deterministic for the same
// (Deals, Seed, Settings) except wall time.
SCampaignSummary RunCampaign(int Deals, uint64_t Seed, int Threads, const CBotSearchSettings &Settings);

// Deals in a two-deployment paired run: 0 rotating EXPERT + two ADVANCED (E),
// 1 all ADVANCED (A). Three deployment campaigns keep E/A/B compatibility.
SCampaignSummary RunPairedCampaign(int Deals, uint64_t Seed, int Threads, const CBotSearchSettings &Settings);
// Full-hand paired run (E vs A) that keeps every completed deal even when
// learned bidding/robbing changes which seat becomes landlord, reporting
// overall, same-landlord, and diff-landlord slices.
SCampaignSummary RunFullHandCampaign(int Deals, uint64_t Seed, int Threads, const CBotSearchSettings &Settings);
// Single-seat BASIC vs ADVANCED reference: 0 rotating BASIC + two ADVANCED,
// 1 all ADVANCED; pair 0 is "A-B_single" (First=A, Second=B_single).
SCampaignSummary RunSingleSeatBaCampaign(int Deals, uint64_t Seed, int Threads, const CBotSearchSettings &Settings);
// Recomputes pair summaries using only the two deployments present in a
// paired campaign; unusable deals in those two arms are never rescued or
// discarded by a third deployment.
void RecomputePairedSummary(SCampaignSummary &Summary);

// JSON serialization of the raw per-hand records (one JSON object per hand)
// and of the campaign summary. Wall timings are serialized but excluded from
// determinism checks.
void WriteRawJsonl(const SCampaignSummary &Summary, std::string &Out);
void WriteSummaryJson(const SCampaignSummary &Summary, std::string &Out);

} // namespace doudizhu_benchmark

#endif
