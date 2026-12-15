#include "doudizhu_benchmark.h"

#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/rules.h>
#include <game/server/doudizhu/session.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace doudizhu_benchmark
{
using namespace doudizhu;

namespace
{
constexpr uint64_t BASE_MASTER_SEED[2] = {0x0F1E2D3C4B5A6978ULL, 0x8877665544332211ULL};
constexpr int GUARD_LIMIT = 40000;

CConfig FastConfig()
{
	CConfig Config;
	Config.m_DealTicks = 2;
	Config.m_BottomRevealTicks = 2;
	Config.m_BidTicks = 2;
	Config.m_RobTicks = 2;
	Config.m_RevealTicks = 2;
	Config.m_PlayTicks = 2;
	Config.m_SettleTicks = 2;
	return Config;
}

// The exact public observation contract used by the product controller and the
// existing bot tests: own hand plus table facts, never another seat's cards.
CBotObservation ObservationFromSession(const CTableSession &Session, int Seat)
{
	CBotObservation Observation;
	Observation.m_Seat = Seat;
	Observation.m_SeatCount = Session.SeatCount();
	Observation.m_State = Session.State();
	Observation.m_Hand = Session.Seat(Seat).m_Hand;
	for(int Other = 0; Other < Observation.m_SeatCount; Other++)
	{
		Observation.m_aHandCounts[Other] = static_cast<int>(Session.Seat(Other).m_Hand.size());
		Observation.m_aPlayCounts[Other] = Session.Seat(Other).m_PlayCount;
		Observation.m_aDoubled[Other] = Session.Seat(Other).m_Doubled;
		Observation.m_aRevealed[Other] = Session.Seat(Other).m_Revealed;
		if(Session.Seat(Other).m_Revealed)
			Observation.m_aPublicHands[Other] = Session.Seat(Other).m_Hand;
	}
	Observation.m_aHistory = Session.ActionHistory();
	Observation.m_LastPlay = Session.LastPlay();
	Observation.m_LastPlaySeat = Session.LastPlaySeat();
	Observation.m_RoundOpen = Session.IsRoundOpen();
	Observation.m_HighestBid = Session.HighestBid();
	Observation.m_LandlordSeat = Session.LandlordSeat();
	Observation.m_LandlordCandidate = Session.LandlordCandidate();
	Observation.m_BombCount = Session.BombCount();
	Observation.m_BaseScore = Session.Config().m_BaseScore;
	Observation.m_MaxMultiplier = Session.Config().m_MaxMultiplier;
	Observation.m_RobEnabled = Session.Config().m_RobEnabled;
	Observation.m_RevealEnabled = Session.Config().m_RevealEnabled;
	Observation.m_FarmerDoubleEnabled = Session.Config().m_FarmerDoubleEnabled;
	Observation.m_CanReveal = Session.CanLandlordReveal() && Session.LandlordSeat() == Seat;
	Observation.m_CanDouble = Session.CanDouble(Seat);
	Observation.m_BottomPublic = Session.BottomCardsPublic();
	if(Observation.m_BottomPublic)
		Observation.m_BottomCards = Session.BottomCards();
	return Observation;
}

uint64_t DecisionSeed(const CTableSession &Session, int Seat, ESessionState State)
{
	// Must match CGameControllerDouDizhu::BuildBotObservation / DriveBotSeat:
	// hand * golden, tick * splitmix, seat * xxhash, state * wyhash.
	uint64_t Seed = (static_cast<uint64_t>(Session.HandIndex()) + 1) * 0x9E3779B97F4A7C15ULL;
	Seed ^= (static_cast<uint64_t>(Session.TickCount()) + 1) * 0xBF58476D1CE4E5B9ULL;
	Seed ^= (static_cast<uint64_t>(Seat) + 1) * 0x94D049BB133111EBULL;
	Seed ^= static_cast<uint64_t>(static_cast<int>(State)) * 0xD6E8FEB86659FD93ULL;
	return Seed;
}

void MergeMetrics(SLevelMetrics &Dst, const SLevelMetrics &Src)
{
	Dst.m_Decisions += Src.m_Decisions;
	Dst.m_PlayDecisions += Src.m_PlayDecisions;
	Dst.m_UsedSearch += Src.m_UsedSearch;
	Dst.m_FellBack += Src.m_FellBack;
	Dst.m_TotalNodes += Src.m_TotalNodes;
	Dst.m_MaxDecisionNodes = std::max(Dst.m_MaxDecisionNodes, Src.m_MaxDecisionNodes);
	Dst.m_TotalWorlds += Src.m_TotalWorlds;
	Dst.m_TotalRejectedWorlds += Src.m_TotalRejectedWorlds;
	Dst.m_MaxDecisionCandidates = std::max(Dst.m_MaxDecisionCandidates, Src.m_MaxDecisionCandidates);
	Dst.m_TotalCandidates += Src.m_TotalCandidates;
	Dst.m_TotalSimulations += Src.m_TotalSimulations;
	Dst.m_MaxDecisionDepth = std::max(Dst.m_MaxDecisionDepth, Src.m_MaxDecisionDepth);
	Dst.m_SearchTruncations += Src.m_SearchTruncations;
	if(Src.m_CoverageSamples > 0)
	{
		Dst.m_MeanSearchCoverage += Src.m_MeanSearchCoverage;
		Dst.m_CoverageSamples += Src.m_CoverageSamples;
	}
	Dst.m_Ms += Src.m_Ms;
	Dst.m_PlayMs += Src.m_PlayMs;
	Dst.m_aPlayLatencyMs.insert(Dst.m_aPlayLatencyMs.end(), Src.m_aPlayLatencyMs.begin(), Src.m_aPlayLatencyMs.end());
}

void AddStratum(const SDealOutcome &Deal, const SHandOutcome &First, const SHandOutcome &Second,
	int FirstSeatWins, int SecondSeatWins, double &DeltaSum, double &DeltaSqSum, SStratumSummary &Stratum)
{
	Stratum.m_Hands++;
	Stratum.m_Wins += FirstSeatWins;
	Stratum.m_OtherWins += SecondSeatWins;
	if(FirstSeatWins && !SecondSeatWins)
		Stratum.m_OnlyFirst++;
	else if(!FirstSeatWins && SecondSeatWins)
		Stratum.m_OnlySecond++;
	const double Delta = static_cast<double>(First.m_aDelta[Deal.m_RotatingSeat] - Second.m_aDelta[Deal.m_RotatingSeat]);
	DeltaSum += Delta;
	DeltaSqSum += Delta * Delta;
}

void FinalizeStratum(double DeltaSum, double DeltaSqSum, SStratumSummary &Stratum)
{
	if(Stratum.m_Hands > 0)
	{
		Stratum.m_FirstRate = static_cast<double>(Stratum.m_Wins) / Stratum.m_Hands;
		Stratum.m_OtherRate = static_cast<double>(Stratum.m_OtherWins) / Stratum.m_Hands;
	}
	Stratum.m_HasDeltaCi = MeanCI(DeltaSum, DeltaSqSum, Stratum.m_Hands, Stratum.m_MeanDelta,
		Stratum.m_DeltaLow, Stratum.m_DeltaHigh);
	if(!Stratum.m_HasDeltaCi)
	{
		Stratum.m_MeanDelta = Stratum.m_Hands > 0 ? DeltaSum / Stratum.m_Hands : 0.0;
		Stratum.m_DeltaLow = 0.0;
		Stratum.m_DeltaHigh = 0.0;
	}
	Stratum.m_McnemarP = McNemarExact(Stratum.m_OnlyFirst, Stratum.m_OnlySecond);
}

void BuildPairSummary(const SCampaignSummary &Summary, int FirstDeploy, int SecondDeploy,
	const char *pName, SPairSummary &Pair)
{
	Pair = SPairSummary();
	Pair.m_Name = pName;
	double DeltaSum = 0.0;
	double DeltaSqSum = 0.0;
	double LandlordDeltaSum = 0.0;
	double LandlordDeltaSqSum = 0.0;
	double FarmerDeltaSum = 0.0;
	double FarmerDeltaSqSum = 0.0;
	double SameLandlordDeltaSum = 0.0;
	double SameLandlordDeltaSqSum = 0.0;
	double DiffLandlordDeltaSum = 0.0;
	double DiffLandlordDeltaSqSum = 0.0;
	for(const SDealOutcome &Deal : Summary.m_aDeals)
	{
		if(!Deal.m_Usable)
			continue;
		const SHandOutcome &First = Deal.m_aHands[FirstDeploy];
		const SHandOutcome &Second = Deal.m_aHands[SecondDeploy];
		const bool FirstIsLandlord = Deal.m_RotatingSeat == First.m_LandlordSeat;
		const bool SecondIsLandlord = Deal.m_RotatingSeat == Second.m_LandlordSeat;
		const bool FirstCampWon = FirstIsLandlord ? First.m_LandlordWon : !First.m_LandlordWon;
		const bool SecondCampWon = SecondIsLandlord ? Second.m_LandlordWon : !Second.m_LandlordWon;

		Pair.m_Deals++;
		Pair.m_FirstWins += FirstCampWon ? 1 : 0;
		Pair.m_SecondWins += SecondCampWon ? 1 : 0;
		if(FirstCampWon && !SecondCampWon)
			Pair.m_OnlyFirst++;
		else if(!FirstCampWon && SecondCampWon)
			Pair.m_OnlySecond++;
		else if(FirstCampWon && SecondCampWon)
			Pair.m_BothWon++;
		else
			Pair.m_BothLost++;

		const long long FirstDelta = First.m_aDelta[Deal.m_RotatingSeat];
		const long long SecondDelta = Second.m_aDelta[Deal.m_RotatingSeat];
		Pair.m_FirstDeltaSum += FirstDelta;
		Pair.m_SecondDeltaSum += SecondDelta;
		const double Delta = static_cast<double>(FirstDelta - SecondDelta);
		DeltaSum += Delta;
		DeltaSqSum += Delta * Delta;

		if(FirstIsLandlord)
			AddStratum(Deal, First, Second, FirstCampWon ? 1 : 0, SecondCampWon ? 1 : 0,
				LandlordDeltaSum, LandlordDeltaSqSum, Pair.m_Landlord);
		else
			AddStratum(Deal, First, Second, FirstCampWon ? 1 : 0, SecondCampWon ? 1 : 0,
				FarmerDeltaSum, FarmerDeltaSqSum, Pair.m_Farmer);

		if(First.m_LandlordSeat == Second.m_LandlordSeat)
			AddStratum(Deal, First, Second, FirstCampWon ? 1 : 0, SecondCampWon ? 1 : 0,
				SameLandlordDeltaSum, SameLandlordDeltaSqSum, Pair.m_SameLandlord);
		else
			AddStratum(Deal, First, Second, FirstCampWon ? 1 : 0, SecondCampWon ? 1 : 0,
				DiffLandlordDeltaSum, DiffLandlordDeltaSqSum, Pair.m_DiffLandlord);
	}
	FinalizeStratum(LandlordDeltaSum, LandlordDeltaSqSum, Pair.m_Landlord);
	FinalizeStratum(FarmerDeltaSum, FarmerDeltaSqSum, Pair.m_Farmer);
	FinalizeStratum(SameLandlordDeltaSum, SameLandlordDeltaSqSum, Pair.m_SameLandlord);
	FinalizeStratum(DiffLandlordDeltaSum, DiffLandlordDeltaSqSum, Pair.m_DiffLandlord);
	if(Pair.m_Deals > 0)
	{
		Pair.m_FirstRate = static_cast<double>(Pair.m_FirstWins) / Pair.m_Deals;
		Pair.m_SecondRate = static_cast<double>(Pair.m_SecondWins) / Pair.m_Deals;
	}
	Wilson95(Pair.m_FirstWins, Pair.m_Deals, Pair.m_FirstRateLow, Pair.m_FirstRateHigh);
	Wilson95(Pair.m_SecondWins, Pair.m_Deals, Pair.m_SecondRateLow, Pair.m_SecondRateHigh);
	Pair.m_HasDeltaCi = MeanCI(DeltaSum, DeltaSqSum, Pair.m_Deals, Pair.m_MeanDelta,
		Pair.m_DeltaLow, Pair.m_DeltaHigh);
	if(!Pair.m_HasDeltaCi)
	{
		Pair.m_MeanDelta = Pair.m_Deals > 0 ? DeltaSum / Pair.m_Deals : 0.0;
		Pair.m_DeltaLow = 0.0;
		Pair.m_DeltaHigh = 0.0;
	}
	Pair.m_McnemarP = McNemarExact(Pair.m_OnlyFirst, Pair.m_OnlySecond);
}

void BuildDeploymentSummary(const SCampaignSummary &Summary, int Deploy, SDeploymentSummary &Out)
{
	Out = SDeploymentSummary();
	for(const SDealOutcome &Deal : Summary.m_aDeals)
	{
		const SHandOutcome &Hand = Deal.m_aHands[Deploy];
		if(!Hand.m_Complete)
			continue;
		Out.m_CompletedHands++;
		if(!Deal.m_Usable)
			continue;
		Out.m_UsableHands++;
		const bool RotatingIsLandlord = Deal.m_RotatingSeat == Hand.m_LandlordSeat;
		const bool CampWon = RotatingIsLandlord ? Hand.m_LandlordWon : !Hand.m_LandlordWon;
		Out.m_CampWins += CampWon ? 1 : 0;
		Out.m_RotatingDoubles += Hand.m_aDoubles[Deal.m_RotatingSeat];
		Out.m_RotatingLandlordHands += RotatingIsLandlord ? 1 : 0;
		const int BidVal = Hand.m_aBidValue[Deal.m_RotatingSeat];
		if(BidVal >= 0 && BidVal <= 3)
			Out.m_aRotatingBids[BidVal]++;
		Out.m_RotatingRobs += Hand.m_aRobs[Deal.m_RotatingSeat];
		Out.m_RotatingReveals += Hand.m_aReveals[Deal.m_RotatingSeat];
		Out.m_RotatingDeltaSum += Hand.m_aDelta[Deal.m_RotatingSeat];
	}
	if(Out.m_UsableHands > 0)
	{
		Out.m_MeanDelta = static_cast<double>(Out.m_RotatingDeltaSum) / Out.m_UsableHands;
		Out.m_WinRate = static_cast<double>(Out.m_CampWins) / Out.m_UsableHands;
	}
	Wilson95(Out.m_CampWins, Out.m_UsableHands, Out.m_WinRateLow, Out.m_WinRateHigh);
}

void BuildLevelSummary(const SCampaignSummary &Summary, int TargetLevel, SLevelSummary &Out)
{
	Out = SLevelSummary();
	for(const SDealOutcome &Deal : Summary.m_aDeals)
	{
		for(int Deploy = 0; Deploy < 3; Deploy++)
		{
			const SHandOutcome &Hand = Deal.m_aHands[Deploy];
			if(!Hand.m_Complete)
				continue;
			int MatchingSeats = 0;
			for(int Seat = 0; Seat < Summary.m_SeatCount; Seat++)
			{
				if(Hand.m_aLevel[Seat] != TargetLevel)
					continue;
				MatchingSeats++;
				Out.m_Doubles += Hand.m_aDoubles[Seat];
			}
			if(MatchingSeats > 0)
			{
				Out.m_SeatHands += MatchingSeats;
				// Hand metrics are already aggregated over every seat of this
				// level in this hand, so they are merged once per hand, never
				// once per matching seat.
				MergeMetrics(Out.m_Metrics, Hand.m_aMetrics[TargetLevel]);
			}
		}
	}
	if(Out.m_Metrics.m_Decisions > 0)
		Out.m_MsPerDecision = Out.m_Metrics.m_Ms / Out.m_Metrics.m_Decisions;
	if(Out.m_Metrics.m_PlayDecisions > 0)
	{
		Out.m_PlayMsPerDecision = Out.m_Metrics.m_PlayMs / Out.m_Metrics.m_PlayDecisions;
		Out.m_FallbackRate = static_cast<double>(Out.m_Metrics.m_FellBack) / Out.m_Metrics.m_PlayDecisions;
		Out.m_SearchRate = static_cast<double>(Out.m_Metrics.m_UsedSearch) / Out.m_Metrics.m_PlayDecisions;
	}
	if(!Out.m_Metrics.m_aPlayLatencyMs.empty())
	{
		std::vector<double> Latencies = Out.m_Metrics.m_aPlayLatencyMs;
		std::sort(Latencies.begin(), Latencies.end());
		const size_t N = Latencies.size();
		auto Quantile = [&](double Q) {
			const size_t Idx = std::min(N - 1, static_cast<size_t>(std::ceil(Q * static_cast<double>(N))) - 1);
			return Latencies[Idx];
		};
		Out.m_PlayMsP50 = Quantile(0.50);
		Out.m_PlayMsP95 = Quantile(0.95);
		Out.m_PlayMsP99 = Quantile(0.99);
		Out.m_PlayMsMax = Latencies.back();
	}
	if(Out.m_Metrics.m_CoverageSamples <= 0)
		Out.m_Metrics.m_MeanSearchCoverage = 0.0;
}

void JsonEscape(std::string &Out, const std::string &Text)
{
	Out.push_back('"');
	for(char c : Text)
	{
		switch(c)
		{
		case '"': Out += "\\\""; break;
		case '\\': Out += "\\\\"; break;
		case '\b': Out += "\\b"; break;
		case '\f': Out += "\\f"; break;
		case '\n': Out += "\\n"; break;
		case '\r': Out += "\\r"; break;
		case '\t': Out += "\\t"; break;
		default:
			if(static_cast<unsigned char>(c) < 0x20)
			{
				char aBuf[8];
				std::snprintf(aBuf, sizeof(aBuf), "\\u%04x", static_cast<unsigned int>(static_cast<unsigned char>(c)));
				Out += aBuf;
			}
			else
			{
				Out.push_back(c);
			}
			break;
		}
	}
	Out.push_back('"');
}

void AppendDouble(std::string &Out, double Value)
{
	if(!std::isfinite(Value))
	{
		Out += "null";
		return;
	}
	char aBuf[64];
	std::snprintf(aBuf, sizeof(aBuf), "%.6f", Value);
	Out += aBuf;
}

void AppendNullableDouble(std::string &Out, bool Valid, double Value)
{
	if(!Valid)
	{
		Out += "null";
		return;
	}
	AppendDouble(Out, Value);
}

void AppendMetricsJson(std::string &Out, const SLevelMetrics &Metrics)
{
	Out += "{";
	Out += "\"decisions\":";
	Out += std::to_string(Metrics.m_Decisions);
	Out += ",\"play_decisions\":";
	Out += std::to_string(Metrics.m_PlayDecisions);
	Out += ",\"used_search\":";
	Out += std::to_string(Metrics.m_UsedSearch);
	Out += ",\"fell_back\":";
	Out += std::to_string(Metrics.m_FellBack);
	Out += ",\"total_nodes\":";
	Out += std::to_string(Metrics.m_TotalNodes);
	Out += ",\"max_decision_nodes\":";
	Out += std::to_string(Metrics.m_MaxDecisionNodes);
	Out += ",\"total_worlds\":";
	Out += std::to_string(Metrics.m_TotalWorlds);
	Out += ",\"total_rejected_worlds\":";
	Out += std::to_string(Metrics.m_TotalRejectedWorlds);
	Out += ",\"max_decision_candidates\":";
	Out += std::to_string(Metrics.m_MaxDecisionCandidates);
	Out += ",\"total_candidates\":";
	Out += std::to_string(Metrics.m_TotalCandidates);
	Out += ",\"total_simulations\":";
	Out += std::to_string(Metrics.m_TotalSimulations);
	Out += ",\"max_decision_depth\":";
	Out += std::to_string(Metrics.m_MaxDecisionDepth);
	Out += ",\"search_truncations\":";
	Out += std::to_string(Metrics.m_SearchTruncations);
	Out += ",\"coverage_samples\":";
	Out += std::to_string(Metrics.m_CoverageSamples);
	Out += ",\"mean_search_coverage\":";
	AppendDouble(Out, MeanSearchCoverage(Metrics));
	Out += ",\"ms\":";
	AppendDouble(Out, Metrics.m_Ms);
	Out += ",\"play_ms\":";
	AppendDouble(Out, Metrics.m_PlayMs);
	Out += "}";
}

void AppendLevelSettingsJson(std::string &Out, const SCampaignSummary &Summary)
{
	Out += "{\"worlds\":";
	Out += std::to_string(Summary.m_Settings.m_Worlds);
	Out += ",\"playouts\":";
	Out += std::to_string(Summary.m_Settings.m_PlayoutsPerWorld);
	Out += ",\"depth\":";
	Out += std::to_string(Summary.m_Settings.m_MaxDepth);
	Out += ",\"candidates\":";
	Out += std::to_string(Summary.m_Settings.m_MaxCandidates);
	Out += ",\"node_budget\":";
	Out += std::to_string(Summary.m_Settings.m_NodeBudget);
	Out += ",\"pass_implies_no_beat\":";
	Out += Summary.m_Settings.m_PassImpliesNoBeat ? "true" : "false";
	Out += ",\"fair_scheduling\":";
	Out += Summary.m_Settings.m_FairScheduling ? "true" : "false";
	Out += "}";
}

void AppendStratumJson(std::string &Out, const SStratumSummary &Stratum)
{
	Out += "{";
	Out += "\"hands\":";
	Out += std::to_string(Stratum.m_Hands);
	Out += ",\"wins\":";
	Out += std::to_string(Stratum.m_Wins);
	Out += ",\"other_wins\":";
	Out += std::to_string(Stratum.m_OtherWins);
	Out += ",\"only_first\":";
	Out += std::to_string(Stratum.m_OnlyFirst);
	Out += ",\"only_second\":";
	Out += std::to_string(Stratum.m_OnlySecond);
	Out += ",\"first_rate\":";
	AppendDouble(Out, Stratum.m_FirstRate);
	Out += ",\"other_rate\":";
	AppendDouble(Out, Stratum.m_OtherRate);
	Out += ",\"mean_delta\":";
	AppendDouble(Out, Stratum.m_MeanDelta);
	Out += ",\"delta_ci95\":[";
	AppendNullableDouble(Out, Stratum.m_HasDeltaCi, Stratum.m_HasDeltaCi ? Stratum.m_DeltaLow : 0.0);
	Out += ",";
	AppendNullableDouble(Out, Stratum.m_HasDeltaCi, Stratum.m_HasDeltaCi ? Stratum.m_DeltaHigh : 0.0);
	Out += "],\"mcnemar_p\":";
	AppendDouble(Out, Stratum.m_McnemarP);
	Out += "}";
}

void AppendPairsJson(std::string &Out, const SCampaignSummary &Summary)
{
	Out += "[";
	for(int i = 0; i < 3; i++)
	{
		if(i > 0)
			Out += ",";
		const SPairSummary &Pair = Summary.m_Pairs[i];
		Out += "{\"name\":";
		JsonEscape(Out, Pair.m_Name);
		Out += ",\"primary\":";
		Out += IsPrimaryPair(i) ? "true" : "false";
		Out += ",\"deals\":";
		Out += std::to_string(Pair.m_Deals);
		Out += ",\"first_wins\":";
		Out += std::to_string(Pair.m_FirstWins);
		Out += ",\"second_wins\":";
		Out += std::to_string(Pair.m_SecondWins);
		Out += ",\"only_first\":";
		Out += std::to_string(Pair.m_OnlyFirst);
		Out += ",\"only_second\":";
		Out += std::to_string(Pair.m_OnlySecond);
		Out += ",\"both_won\":";
		Out += std::to_string(Pair.m_BothWon);
		Out += ",\"both_lost\":";
		Out += std::to_string(Pair.m_BothLost);
		Out += ",\"first_rate\":";
		AppendDouble(Out, Pair.m_FirstRate);
		Out += ",\"second_rate\":";
		AppendDouble(Out, Pair.m_SecondRate);
		Out += ",\"first_ci95\":[";
		AppendDouble(Out, Pair.m_FirstRateLow);
		Out += ",";
		AppendDouble(Out, Pair.m_FirstRateHigh);
		Out += "],\"second_ci95\":[";
		AppendDouble(Out, Pair.m_SecondRateLow);
		Out += ",";
		AppendDouble(Out, Pair.m_SecondRateHigh);
		Out += "],\"first_delta_sum\":";
		Out += std::to_string(Pair.m_FirstDeltaSum);
		Out += ",\"second_delta_sum\":";
		Out += std::to_string(Pair.m_SecondDeltaSum);
		Out += ",\"mean_delta\":";
		AppendDouble(Out, Pair.m_MeanDelta);
		Out += ",\"delta_ci95\":[";
		AppendNullableDouble(Out, Pair.m_HasDeltaCi, Pair.m_HasDeltaCi ? Pair.m_DeltaLow : 0.0);
		Out += ",";
		AppendNullableDouble(Out, Pair.m_HasDeltaCi, Pair.m_HasDeltaCi ? Pair.m_DeltaHigh : 0.0);
		Out += "],\"mcnemar_p\":";
		AppendDouble(Out, Pair.m_McnemarP);
		Out += ",\"landlord\":";
		AppendStratumJson(Out, Pair.m_Landlord);
		Out += ",\"farmer\":";
		AppendStratumJson(Out, Pair.m_Farmer);
		Out += ",\"same_landlord\":";
		AppendStratumJson(Out, Pair.m_SameLandlord);
		Out += ",\"diff_landlord\":";
		AppendStratumJson(Out, Pair.m_DiffLandlord);
		Out += "}";
	}
	Out += "]";
}

void AppendDeploymentsJson(std::string &Out, const SCampaignSummary &Summary)
{
	Out += "[";
	for(int i = 0; i < 3; i++)
	{
		if(i > 0)
			Out += ",";
		const SDeploymentSummary &Deploy = Summary.m_aDeployments[i];
		Out += "{\"name\":";
		JsonEscape(Out, DeploymentName(i));
		Out += ",\"completed_hands\":";
		Out += std::to_string(Deploy.m_CompletedHands);
		Out += ",\"usable_hands\":";
		Out += std::to_string(Deploy.m_UsableHands);
		Out += ",\"camp_wins\":";
		Out += std::to_string(Deploy.m_CampWins);
		Out += ",\"rotating_doubles\":";
		Out += std::to_string(Deploy.m_RotatingDoubles);
		Out += ",\"rotating_delta_sum\":";
		Out += std::to_string(Deploy.m_RotatingDeltaSum);
		Out += ",\"mean_delta\":";
		AppendDouble(Out, Deploy.m_MeanDelta);
		Out += ",\"win_rate\":";
		AppendDouble(Out, Deploy.m_WinRate);
		Out += ",\"win_rate_ci95\":[";
		AppendDouble(Out, Deploy.m_WinRateLow);
		Out += ",";
		AppendDouble(Out, Deploy.m_WinRateHigh);
		Out += "]}";
	}
	Out += "]";
}

void AppendLevelsJson(std::string &Out, const SCampaignSummary &Summary)
{
	Out += "[";
	for(int i = 0; i < 3; i++)
	{
		if(i > 0)
			Out += ",";
		const SLevelSummary &Level = Summary.m_aLevels[i];
		Out += "{\"level\":";
		JsonEscape(Out, LevelName(static_cast<EBotLevel>(i)));
		Out += ",\"level_id\":";
		Out += std::to_string(i);
		Out += ",\"seat_hands\":";
		Out += std::to_string(Level.m_SeatHands);
		Out += ",\"doubles\":";
		Out += std::to_string(Level.m_Doubles);
		Out += ",\"metrics\":";
		AppendMetricsJson(Out, Level.m_Metrics);
		Out += ",\"ms_per_decision\":";
		AppendDouble(Out, Level.m_MsPerDecision);
		Out += ",\"play_ms_per_decision\":";
		AppendDouble(Out, Level.m_PlayMsPerDecision);
		Out += ",\"play_ms_p50\":";
		AppendDouble(Out, Level.m_PlayMsP50);
		Out += ",\"play_ms_p95\":";
		AppendDouble(Out, Level.m_PlayMsP95);
		Out += ",\"play_ms_p99\":";
		AppendDouble(Out, Level.m_PlayMsP99);
		Out += ",\"play_ms_max\":";
		AppendDouble(Out, Level.m_PlayMsMax);
		Out += ",\"fallback_rate\":";
		AppendDouble(Out, Level.m_FallbackRate);
		Out += ",\"search_rate\":";
		AppendDouble(Out, Level.m_SearchRate);
		Out += "}";
	}
	Out += "]";
}
} // namespace

double MeanSearchCoverage(const SLevelMetrics &Metrics)
{
	if(Metrics.m_CoverageSamples <= 0)
		return 0.0;
	const double Mean = Metrics.m_MeanSearchCoverage / static_cast<double>(Metrics.m_CoverageSamples);
	return std::max(0.0, std::min(1.0, Mean));
}

const char *DeploymentName(int Deployment)
{
	switch(Deployment)
	{
	case 0: return "E";
	case 1: return "A";
	case 2: return "B";
	default: return "invalid";
	}
}

const char *LevelName(EBotLevel Level)
{
	switch(Level)
	{
	case EBotLevel::BASIC: return "basic";
	case EBotLevel::ADVANCED: return "advanced";
	case EBotLevel::EXPERT: return "expert";
	default: return "unknown";
	}
}

const char *PairName(int Pair)
{
	switch(Pair)
	{
	case 0: return "E-A";
	case 1: return "A-B";
	case 2: return "E-B";
	default: return "invalid";
	}
}

CBotSearchSettings ProductBenchmarkSettings()
{
	CBotSearchSettings Settings;
	Settings.m_Worlds = 12;
	Settings.m_PlayoutsPerWorld = 2;
	Settings.m_MaxDepth = 24;
	Settings.m_MaxCandidates = 10;
	Settings.m_NodeBudget = 12000;
	Settings.m_PassImpliesNoBeat = true;
	Settings.m_FairScheduling = false;
	return Settings;
}

void DeploymentLevels(int Deployment, int RotatingSeat, EBotLevel aLevel[MAX_SEATS])
{
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
		aLevel[Seat] = EBotLevel::BASIC;
	if(RotatingSeat < 0 || RotatingSeat >= 3)
		return;
	for(int Seat = 0; Seat < 3; Seat++)
	{
		switch(Deployment)
		{
		case 0:
			aLevel[Seat] = Seat == RotatingSeat ? EBotLevel::EXPERT : EBotLevel::ADVANCED;
			break;
		case 1:
			aLevel[Seat] = EBotLevel::ADVANCED;
			break;
		case 2:
			aLevel[Seat] = EBotLevel::BASIC;
			break;
		default:
			break;
		}
	}
}

bool IsPrimaryPair(int Pair)
{
	return Pair == 0;
}

double McNemarExact(int OnlyA, int OnlyB)
{
	const int N = OnlyA + OnlyB;
	if(N == 0)
		return 1.0;
	const int Low = std::min(OnlyA, OnlyB);
	double LogSum = -1e300;
	for(int K = 0; K <= Low; K++)
	{
		double LogChoose = 0.0;
		for(int I = 0; I < K; I++)
			LogChoose += std::log(static_cast<double>(N - I)) - std::log(static_cast<double>(I + 1));
		const double LogTerm = LogChoose - static_cast<double>(N) * std::log(2.0);
		if(LogSum < -1e299)
			LogSum = LogTerm;
		else
		{
			const double Max = std::max(LogSum, LogTerm);
			LogSum = Max + std::log(std::exp(LogSum - Max) + std::exp(LogTerm - Max));
		}
	}
	return std::min(1.0, 2.0 * std::exp(LogSum));
}

void Wilson95(int Wins, int Total, double &Low, double &High)
{
	if(Total <= 0)
	{
		Low = 0.0;
		High = 1.0;
		return;
	}
	const double Z = 1.959963984540054;
	const double N = static_cast<double>(Total);
	const double P = static_cast<double>(Wins) / N;
	const double Denom = 1.0 + Z * Z / N;
	const double Center = (P + Z * Z / (2.0 * N)) / Denom;
	const double Half = Z * std::sqrt(P * (1.0 - P) / N + Z * Z / (4.0 * N * N)) / Denom;
	Low = std::max(0.0, Center - Half);
	High = std::min(1.0, Center + Half);
}

bool MeanCI(double Sum, double SqSum, int Count, double &Mean, double &Low, double &High)
{
	if(Count < 2)
		return false;
	Mean = Sum / static_cast<double>(Count);
	const double Variance = (SqSum - Sum * Sum / static_cast<double>(Count)) / static_cast<double>(Count - 1);
	const double Se = std::sqrt(std::max(0.0, Variance) / static_cast<double>(Count));
	const double Z = 1.959963984540054;
	Low = Mean - Z * Se;
	High = Mean + Z * Se;
	return true;
}

SHandOutcome PlayHand(const uint64_t aSeed[2], const EBotLevel aLevel[MAX_SEATS],
	const CBotSearchSettings &Settings)
{
	SHandOutcome Outcome;
	CTableSession Session;
	if(!Session.Init(FastConfig(), aSeed))
	{
		Outcome.m_InitializeFailed = true;
		Outcome.m_Error = "session init failed";
		return Outcome;
	}
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
		Session.SetBot(Seat, true);
	char aStartError[128] = "";
	if(!Session.TryStartFullTable(aStartError, sizeof(aStartError)))
	{
		Outcome.m_InitializeFailed = true;
		Outcome.m_Error = std::string("table did not start: ") + aStartError;
		return Outcome;
	}

	int Guard = 0;
	while(Session.State() != ESessionState::LOBBY && Guard < GUARD_LIMIT && Outcome.m_FailedActions == 0)
	{
		Guard++;
		const ESessionState State = Session.State();
		if(State == ESessionState::DEALING || State == ESessionState::SETTLING)
		{
			if(State == ESessionState::DEALING)
			{
				for(int S = 0; S < MAX_SEATS; S++)
				{
					Outcome.m_aBidValue[S] = -1;
					Outcome.m_aRobs[S] = 0;
					Outcome.m_aReveals[S] = 0;
				}
			}
			Session.Tick();
			continue;
		}
		const int Seat = Session.ActingSeat();
		if(Seat < 0)
		{
			Session.Tick();
			continue;
		}
		const EBotLevel Level = aLevel[Seat];
		const CBotObservation Observation = ObservationFromSession(Session, Seat);
		const uint64_t Seed = DecisionSeed(Session, Seat, State);
		const auto Start = std::chrono::steady_clock::now();
		const CBotDecision Decision = ChooseBotAction(Observation, Level, Settings, Seed);
		const double Ms = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - Start)
					 .count();
		const int LevelIndex = static_cast<int>(Level);
		SLevelMetrics &Metrics = Outcome.m_aMetrics[LevelIndex];
		Metrics.m_Decisions++;
		Metrics.m_Ms += Ms;
		if(State == ESessionState::PLAYING)
		{
			Metrics.m_PlayDecisions++;
			Metrics.m_PlayMs += Ms;
			Metrics.m_aPlayLatencyMs.push_back(Ms);
			if(Decision.m_UsedSearch)
				Metrics.m_UsedSearch++;
			if(Decision.m_FellBack)
				Metrics.m_FellBack++;
			Metrics.m_TotalNodes += Decision.m_Nodes;
			Metrics.m_MaxDecisionNodes = std::max(Metrics.m_MaxDecisionNodes, Decision.m_Nodes);
			Metrics.m_TotalWorlds += Decision.m_Worlds;
			Metrics.m_TotalRejectedWorlds += Decision.m_RejectedWorlds;
			Metrics.m_MaxDecisionCandidates = std::max(Metrics.m_MaxDecisionCandidates, Decision.m_Candidates);
			Metrics.m_TotalCandidates += Decision.m_Candidates;
			Metrics.m_TotalSimulations += Decision.m_Simulations;
			Metrics.m_MaxDecisionDepth = std::max(Metrics.m_MaxDecisionDepth, Decision.m_MaxDepthReached);
			if(Decision.m_Coverage >= 0.0)
			{
				Metrics.m_MeanSearchCoverage += Decision.m_Coverage;
				Metrics.m_CoverageSamples++;
				if(Decision.m_Coverage < 0.999999)
					Metrics.m_SearchTruncations++;
			}
			if(Decision.m_Nodes > Settings.m_NodeBudget)
			{
				Outcome.m_FailedActions++;
				Outcome.m_Error = "node budget exceeded";
				break;
			}
		}

		if(State == ESessionState::PLAYING && BotWantsToDouble(Observation, Level))
		{
			char aDoubleError[128] = "";
			if(Session.Double(Seat, aDoubleError, sizeof(aDoubleError)))
				Outcome.m_aDoubles[Seat]++;
		}

		char aError[128] = "";
		bool Applied = false;
		switch(State)
		{
		case ESessionState::BIDDING:
			Applied = Session.Bid(Seat, Decision.m_Action.m_Value, aError, sizeof(aError));
			if(Applied && Seat >= 0 && Seat < MAX_SEATS)
				Outcome.m_aBidValue[Seat] = Decision.m_Action.m_Value;
			break;
		case ESessionState::ROBBING:
			Applied = Decision.m_Action.m_Type == EActionType::ROB ? Session.Rob(Seat, aError, sizeof(aError)) :
																	  Session.DeclineRob(Seat, aError, sizeof(aError));
			if(Applied && Decision.m_Action.m_Type == EActionType::ROB && Seat >= 0 && Seat < MAX_SEATS)
				Outcome.m_aRobs[Seat]++;
			break;
		case ESessionState::REVEAL:
			Applied = Decision.m_Action.m_Type == EActionType::REVEAL ? Session.Reveal(Seat, aError, sizeof(aError)) :
																		Session.DeclineReveal(aError, sizeof(aError));
			if(Applied && Decision.m_Action.m_Type == EActionType::REVEAL && Seat >= 0 && Seat < MAX_SEATS)
				Outcome.m_aReveals[Seat]++;
			break;
		case ESessionState::PLAYING:
			if(Decision.m_Action.m_Type == EActionType::PLAY)
				Applied = Session.Play(Seat, Decision.m_Action.m_Cards, aError, sizeof(aError));
			else
				Applied = Session.Pass(Seat, aError, sizeof(aError));
			break;
		default:
			break;
		}
		if(!Applied)
		{
			Outcome.m_FailedActions++;
			char aDetail[256];
			std::snprintf(aDetail, sizeof(aDetail), "rejected; seat=%d state=%s error=%s", Seat,
				SessionStateName(State), aError);
			Outcome.m_Error = aDetail;
			break;
		}
	}
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
		Outcome.m_aLevel[Seat] = static_cast<int>(aLevel[Seat]);
	if(Outcome.m_FailedActions > 0)
		return Outcome;
	if(Session.State() != ESessionState::LOBBY)
	{
		Outcome.m_GuardExhausted = true;
		Outcome.m_Error = "guard exhausted";
		return Outcome;
	}
	const CSettleResult &Settle = Session.SettleResult();
	if(!Settle.m_Valid)
	{
		Outcome.m_InvalidSettle = true;
		Outcome.m_Error = "invalid settle";
		return Outcome;
	}
	Outcome.m_Complete = true;
	Outcome.m_LandlordSeat = Settle.m_LandlordSeat;
	Outcome.m_LandlordWon = Settle.m_LandlordWon;
	Outcome.m_PotMultiplier = Settle.m_PotMultiplier;
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
		Outcome.m_aDelta[Seat] = Settle.m_aDelta[Seat];
	return Outcome;
}

SDealOutcome PlayDeal(int Deal, uint64_t SeedA, uint64_t SeedB, const CBotSearchSettings &Settings)
{
	SDealOutcome DealOutcome;
	DealOutcome.m_Deal = Deal;
	DealOutcome.m_RotatingSeat = Deal % 3;
	DealOutcome.m_aSeed[0] = SeedA;
	DealOutcome.m_aSeed[1] = SeedB;
	for(int Deploy = 0; Deploy < 3; Deploy++)
	{
		EBotLevel aLevel[MAX_SEATS];
		DeploymentLevels(Deploy, DealOutcome.m_RotatingSeat, aLevel);
		DealOutcome.m_aHands[Deploy] = PlayHand(DealOutcome.m_aSeed, aLevel, Settings);
	}
	bool AllComplete = true;
	for(int Deploy = 0; Deploy < 3; Deploy++)
		AllComplete = AllComplete && DealOutcome.m_aHands[Deploy].m_Complete;
	if(!AllComplete)
		return DealOutcome;
	const int Landlord = DealOutcome.m_aHands[0].m_LandlordSeat;
	if(DealOutcome.m_aHands[1].m_LandlordSeat != Landlord || DealOutcome.m_aHands[2].m_LandlordSeat != Landlord)
	{
		DealOutcome.m_LandlordMismatch = true;
		return DealOutcome;
	}
	DealOutcome.m_Usable = true;
	return DealOutcome;
}

SDealOutcome PlayPairedDeal(int Deal, uint64_t SeedA, uint64_t SeedB, const CBotSearchSettings &Settings,
	bool AllowLandlordDiff = false)
{
	SDealOutcome DealOutcome;
	DealOutcome.m_Deal = Deal;
	DealOutcome.m_RotatingSeat = Deal % 3;
	DealOutcome.m_aSeed[0] = SeedA;
	DealOutcome.m_aSeed[1] = SeedB;
	for(int Deploy = 0; Deploy < 2; Deploy++)
	{
		EBotLevel aLevel[MAX_SEATS];
		DeploymentLevels(Deploy, DealOutcome.m_RotatingSeat, aLevel);
		DealOutcome.m_aHands[Deploy] = PlayHand(DealOutcome.m_aSeed, aLevel, Settings);
	}
	if(!DealOutcome.m_aHands[0].m_Complete || !DealOutcome.m_aHands[1].m_Complete)
		return DealOutcome;
	if(DealOutcome.m_aHands[0].m_LandlordSeat != DealOutcome.m_aHands[1].m_LandlordSeat)
	{
		DealOutcome.m_LandlordMismatch = true;
		if(!AllowLandlordDiff)
			return DealOutcome;
	}
	DealOutcome.m_Usable = true;
	return DealOutcome;
}

namespace
{
SCampaignSummary RunCampaignImpl(int Deals, uint64_t Seed, int Threads,
	const CBotSearchSettings &Settings, bool PairedOnly, bool AllowLandlordDiff);
}

SCampaignSummary RunCampaign(int Deals, uint64_t Seed, int Threads, const CBotSearchSettings &Settings)
{
	return RunCampaignImpl(Deals, Seed, Threads, Settings, false, false);
}

SCampaignSummary RunPairedCampaign(int Deals, uint64_t Seed, int Threads, const CBotSearchSettings &Settings)
{
	return RunCampaignImpl(Deals, Seed, Threads, Settings, true, false);
}

SCampaignSummary RunFullHandCampaign(int Deals, uint64_t Seed, int Threads, const CBotSearchSettings &Settings)
{
	return RunCampaignImpl(Deals, Seed, Threads, Settings, true, true);
}

namespace
{
SCampaignSummary RunSingleSeatBaImpl(int Deals, uint64_t Seed, int Threads, const CBotSearchSettings &Settings)
{
	SCampaignSummary Summary;
	Summary.m_RequestedDeals = std::max(0, Deals);
	Summary.m_Deals = Summary.m_RequestedDeals;
	Summary.m_Threads = std::max(1, Threads);
	Summary.m_Seed = Seed;
	Summary.m_Settings = Settings;
	Summary.m_SeatCount = 3;
	Summary.m_CpuCores = static_cast<int>(std::thread::hardware_concurrency());
	Summary.m_DebugBuild =
#ifdef CONF_DEBUG
		true;
#else
		false;
#endif
	Summary.m_aMasterSeed[0] = BASE_MASTER_SEED[0] + Seed * 0xD6E8FEB86659FD93ULL;
	Summary.m_aMasterSeed[1] = BASE_MASTER_SEED[1] ^ (Seed + 1) * 0x94D049BB133111EBULL;
	Summary.m_aDeals.resize(Summary.m_Deals);

	const auto CampaignStart = std::chrono::steady_clock::now();
	const int Workers = std::min(Summary.m_Threads, std::max(1, Summary.m_Deals));
	std::vector<std::thread> aThreads;
	aThreads.reserve(Workers);
	for(int Worker = 0; Worker < Workers; Worker++)
	{
		aThreads.emplace_back([&, Worker]() {
			for(int Deal = Worker; Deal < Summary.m_Deals; Deal += Workers)
			{
				const uint64_t SeedA = Summary.m_aMasterSeed[0] +
					static_cast<uint64_t>(Deal) * 0x9E3779B97F4A7C15ULL;
				const uint64_t SeedB = Summary.m_aMasterSeed[1] ^
					(static_cast<uint64_t>(Deal) + 1) * 0xD6E8FEB86659FD93ULL;
				SDealOutcome DealOutcome;
				DealOutcome.m_Deal = Deal;
				DealOutcome.m_RotatingSeat = Deal % 3;
				DealOutcome.m_aSeed[0] = SeedA;
				DealOutcome.m_aSeed[1] = SeedB;
				for(int Deploy = 0; Deploy < 2; Deploy++)
				{
					EBotLevel aLevel[MAX_SEATS];
					for(int Seat = 0; Seat < MAX_SEATS; Seat++)
						aLevel[Seat] = EBotLevel::ADVANCED;
					if(Deploy == 0 && DealOutcome.m_RotatingSeat >= 0 && DealOutcome.m_RotatingSeat < 3)
						aLevel[DealOutcome.m_RotatingSeat] = EBotLevel::BASIC;
					DealOutcome.m_aHands[Deploy] = PlayHand(DealOutcome.m_aSeed, aLevel, Settings);
				}
				if(DealOutcome.m_aHands[0].m_Complete && DealOutcome.m_aHands[1].m_Complete)
				{
					if(DealOutcome.m_aHands[0].m_LandlordSeat != DealOutcome.m_aHands[1].m_LandlordSeat)
						DealOutcome.m_LandlordMismatch = true;
					else
						DealOutcome.m_Usable = true;
				}
				Summary.m_aDeals[Deal] = DealOutcome;
			}
		});
	}
	for(std::thread &Thread : aThreads)
		Thread.join();
	Summary.m_WallSeconds = std::chrono::duration<double>(
		std::chrono::steady_clock::now() - CampaignStart)
					.count();

	Summary.m_TotalHands = Summary.m_Deals * 2;
	for(const SDealOutcome &Deal : Summary.m_aDeals)
	{
		for(int Deploy = 0; Deploy < 2; Deploy++)
		{
			const SHandOutcome &Hand = Deal.m_aHands[Deploy];
			if(Hand.m_Complete)
				Summary.m_CompletedHands++;
			if(Hand.m_InitializeFailed)
				Summary.m_InitializeFailed++;
			if(Hand.m_GuardExhausted)
				Summary.m_GuardExhausted++;
			if(Hand.m_InvalidSettle)
				Summary.m_InvalidSettle++;
			Summary.m_FailedActions += Hand.m_FailedActions;
			if(Summary.m_FirstError.empty() && !Hand.m_Error.empty())
				Summary.m_FirstError = Hand.m_Error;
		}
		if(Deal.m_LandlordMismatch)
			Summary.m_LandlordMismatch++;
		if(Deal.m_Usable)
			Summary.m_UsableDeals++;
	}
	for(int Deploy = 0; Deploy < 2; Deploy++)
		BuildDeploymentSummary(Summary, Deploy, Summary.m_aDeployments[Deploy]);
	BuildPairSummary(Summary, 1, 0, "A-B_single", Summary.m_Pairs[0]);
	Summary.m_Pairs[1] = SPairSummary();
	Summary.m_Pairs[2] = SPairSummary();
	for(int Level = 0; Level < 3; Level++)
		BuildLevelSummary(Summary, Level, Summary.m_aLevels[Level]);
	return Summary;
}
} // namespace

SCampaignSummary RunSingleSeatBaCampaign(int Deals, uint64_t Seed, int Threads, const CBotSearchSettings &Settings)
{
	return RunSingleSeatBaImpl(Deals, Seed, Threads, Settings);
}

void RecomputePairedSummary(SCampaignSummary &Summary)
{
	Summary.m_TotalHands = Summary.m_Deals * 2;
	Summary.m_CompletedHands = 0;
	Summary.m_InitializeFailed = 0;
	Summary.m_GuardExhausted = 0;
	Summary.m_InvalidSettle = 0;
	Summary.m_FailedActions = 0;
	Summary.m_LandlordMismatch = 0;
	Summary.m_UsableDeals = 0;
	Summary.m_FirstError.clear();
	for(const SDealOutcome &Deal : Summary.m_aDeals)
	{
		for(int Deploy = 0; Deploy < 2; Deploy++)
		{
			const SHandOutcome &Hand = Deal.m_aHands[Deploy];
			if(Hand.m_Complete)
				Summary.m_CompletedHands++;
			if(Hand.m_InitializeFailed)
				Summary.m_InitializeFailed++;
			if(Hand.m_GuardExhausted)
				Summary.m_GuardExhausted++;
			if(Hand.m_InvalidSettle)
				Summary.m_InvalidSettle++;
			Summary.m_FailedActions += Hand.m_FailedActions;
			if(Summary.m_FirstError.empty() && !Hand.m_Error.empty())
				Summary.m_FirstError = Hand.m_Error;
		}
		if(Deal.m_LandlordMismatch)
			Summary.m_LandlordMismatch++;
		if(Deal.m_Usable)
			Summary.m_UsableDeals++;
	}
	for(int Deploy = 0; Deploy < 2; Deploy++)
		BuildDeploymentSummary(Summary, Deploy, Summary.m_aDeployments[Deploy]);
	Summary.m_aDeployments[2] = SDeploymentSummary();
	BuildPairSummary(Summary, 0, 1, "E-A", Summary.m_Pairs[0]);
	Summary.m_Pairs[1] = SPairSummary();
	Summary.m_Pairs[2] = SPairSummary();
	for(int Level = 0; Level < 3; Level++)
		BuildLevelSummary(Summary, Level, Summary.m_aLevels[Level]);
}

namespace
{
SCampaignSummary RunCampaignImpl(int Deals, uint64_t Seed, int Threads, const CBotSearchSettings &Settings,
	bool PairedOnly, bool AllowLandlordDiff)
{
	SCampaignSummary Summary;
	Summary.m_RequestedDeals = std::max(0, Deals);
	Summary.m_Deals = Summary.m_RequestedDeals;
	Summary.m_Threads = std::max(1, Threads);
	Summary.m_Seed = Seed;
	Summary.m_Settings = Settings;
	Summary.m_SeatCount = 3;
	Summary.m_CpuCores = static_cast<int>(std::thread::hardware_concurrency());
	Summary.m_DebugBuild =
#ifdef CONF_DEBUG
		true;
#else
		false;
#endif
	Summary.m_aMasterSeed[0] = BASE_MASTER_SEED[0] + Seed * 0xD6E8FEB86659FD93ULL;
	Summary.m_aMasterSeed[1] = BASE_MASTER_SEED[1] ^ (Seed + 1) * 0x94D049BB133111EBULL;
	Summary.m_aDeals.resize(Summary.m_Deals);

	const auto CampaignStart = std::chrono::steady_clock::now();
	const int Workers = std::min(Summary.m_Threads, std::max(1, Summary.m_Deals));
	std::vector<std::thread> aThreads;
	aThreads.reserve(Workers);
	for(int Worker = 0; Worker < Workers; Worker++)
	{
		aThreads.emplace_back([&, Worker]() {
			for(int Deal = Worker; Deal < Summary.m_Deals; Deal += Workers)
			{
				const uint64_t SeedA = Summary.m_aMasterSeed[0] +
					static_cast<uint64_t>(Deal) * 0x9E3779B97F4A7C15ULL;
				const uint64_t SeedB = Summary.m_aMasterSeed[1] ^
					(static_cast<uint64_t>(Deal) + 1) * 0xD6E8FEB86659FD93ULL;
				Summary.m_aDeals[Deal] = PairedOnly ?
					PlayPairedDeal(Deal, SeedA, SeedB, Settings, AllowLandlordDiff) :
					PlayDeal(Deal, SeedA, SeedB, Settings);
			}
		});
	}
	for(std::thread &Thread : aThreads)
		Thread.join();
	Summary.m_WallSeconds = std::chrono::duration<double>(
		std::chrono::steady_clock::now() - CampaignStart)
					.count();

	Summary.m_TotalHands = Summary.m_Deals * (PairedOnly ? 2 : 3);
	const int Deployments = PairedOnly ? 2 : 3;
	for(const SDealOutcome &Deal : Summary.m_aDeals)
	{
		for(int Deploy = 0; Deploy < Deployments; Deploy++)
		{
			const SHandOutcome &Hand = Deal.m_aHands[Deploy];
			if(Hand.m_Complete)
				Summary.m_CompletedHands++;
			if(Hand.m_InitializeFailed)
				Summary.m_InitializeFailed++;
			if(Hand.m_GuardExhausted)
				Summary.m_GuardExhausted++;
			if(Hand.m_InvalidSettle)
				Summary.m_InvalidSettle++;
			Summary.m_FailedActions += Hand.m_FailedActions;
			if(Summary.m_FirstError.empty() && !Hand.m_Error.empty())
				Summary.m_FirstError = Hand.m_Error;
		}
		if(Deal.m_LandlordMismatch)
			Summary.m_LandlordMismatch++;
		if(Deal.m_Usable)
			Summary.m_UsableDeals++;
	}
	for(int Deploy = 0; Deploy < Deployments; Deploy++)
		BuildDeploymentSummary(Summary, Deploy, Summary.m_aDeployments[Deploy]);
	if(PairedOnly)
	{
		BuildPairSummary(Summary, 0, 1, "E-A", Summary.m_Pairs[0]);
		Summary.m_Pairs[1] = SPairSummary();
		Summary.m_Pairs[2] = SPairSummary();
	}
	else
	{
		BuildPairSummary(Summary, 0, 1, "E-A", Summary.m_Pairs[0]);
		BuildPairSummary(Summary, 1, 2, "A-B", Summary.m_Pairs[1]);
		BuildPairSummary(Summary, 0, 2, "E-B", Summary.m_Pairs[2]);
	}
	for(int Level = 0; Level < 3; Level++)
		BuildLevelSummary(Summary, Level, Summary.m_aLevels[Level]);
	return Summary;
}
} // namespace

void WriteRawJsonl(const SCampaignSummary &Summary, std::string &Out)
{
	Out.clear();
	const int Deployments = Summary.m_Pairs[1].m_Name.empty() ? 2 : 3;
	for(const SDealOutcome &Deal : Summary.m_aDeals)
	{
		for(int Deploy = 0; Deploy < Deployments; Deploy++)
		{
			const SHandOutcome &Hand = Deal.m_aHands[Deploy];
			Out += "{\"deal\":";
			Out += std::to_string(Deal.m_Deal);
			Out += ",\"rotating_seat\":";
			Out += std::to_string(Deal.m_RotatingSeat);
			Out += ",\"deployment\":";
			JsonEscape(Out, DeploymentName(Deploy));
			Out += ",\"usable_deal\":";
			Out += Deal.m_Usable ? "true" : "false";
			Out += ",\"landlord_mismatch\":";
			Out += Deal.m_LandlordMismatch ? "true" : "false";
			Out += ",\"seed\":[";
			Out += std::to_string(Deal.m_aSeed[0]);
			Out += ",";
			Out += std::to_string(Deal.m_aSeed[1]);
			Out += "],\"levels\":[";
			for(int Seat = 0; Seat < 3; Seat++)
			{
				if(Seat > 0)
					Out += ",";
				JsonEscape(Out, LevelName(static_cast<EBotLevel>(Hand.m_aLevel[Seat])));
			}
			Out += "],\"complete\":";
			Out += Hand.m_Complete ? "true" : "false";
			Out += ",\"init_failed\":";
			Out += Hand.m_InitializeFailed ? "true" : "false";
			Out += ",\"guard_exhausted\":";
			Out += Hand.m_GuardExhausted ? "true" : "false";
			Out += ",\"invalid_settle\":";
			Out += Hand.m_InvalidSettle ? "true" : "false";
			Out += ",\"failed_actions\":";
			Out += std::to_string(Hand.m_FailedActions);
			Out += ",\"landlord\":";
			Out += std::to_string(Hand.m_LandlordSeat);
			Out += ",\"landlord_won\":";
			Out += Hand.m_LandlordWon ? "true" : "false";
			Out += ",\"camp_won\":";
			if(Hand.m_Complete && Deal.m_Usable)
			{
				const bool RotatingIsLandlord = Deal.m_RotatingSeat == Hand.m_LandlordSeat;
				const bool CampWon = RotatingIsLandlord ? Hand.m_LandlordWon : !Hand.m_LandlordWon;
				Out += CampWon ? "true" : "false";
			}
			else
			{
				Out += "null";
			}
			Out += ",\"delta\":[";
			for(int Seat = 0; Seat < 3; Seat++)
			{
				if(Seat > 0)
					Out += ",";
				Out += std::to_string(Hand.m_aDelta[Seat]);
			}
			Out += "],\"doubles\":[";
			for(int Seat = 0; Seat < 3; Seat++)
			{
				if(Seat > 0)
					Out += ",";
				Out += std::to_string(Hand.m_aDoubles[Seat]);
			}
			Out += "],\"metrics\":{";
			for(int Level = 0; Level < 3; Level++)
			{
				if(Level > 0)
					Out += ",";
				JsonEscape(Out, LevelName(static_cast<EBotLevel>(Level)));
				Out += ":";
				AppendMetricsJson(Out, Hand.m_aMetrics[Level]);
			}
			Out += "},\"error\":";
			JsonEscape(Out, Hand.m_Error);
			Out += "}\n";
		}
	}
}

void WriteSummaryJson(const SCampaignSummary &Summary, std::string &Out)
{
	Out.clear();
	Out += "{\"requested_deals\":";
	Out += std::to_string(Summary.m_RequestedDeals);
	Out += ",\"deals\":";
	Out += std::to_string(Summary.m_Deals);
	Out += ",\"threads\":";
	Out += std::to_string(Summary.m_Threads);
	Out += ",\"seed\":";
	Out += std::to_string(Summary.m_Seed);
	Out += ",\"master_seed\":[";
	Out += std::to_string(Summary.m_aMasterSeed[0]);
	Out += ",";
	Out += std::to_string(Summary.m_aMasterSeed[1]);
	Out += "],\"seat_count\":";
	Out += std::to_string(Summary.m_SeatCount);
	Out += ",\"cpu_cores\":";
	Out += std::to_string(Summary.m_CpuCores);
	Out += ",\"build\":";
	JsonEscape(Out, Summary.m_DebugBuild ? "Debug" : "Release");
	Out += ",\"settings\":";
	AppendLevelSettingsJson(Out, Summary);
	Out += ",\"total_hands\":";
	Out += std::to_string(Summary.m_TotalHands);
	Out += ",\"completed_hands\":";
	Out += std::to_string(Summary.m_CompletedHands);
	Out += ",\"init_failed\":";
	Out += std::to_string(Summary.m_InitializeFailed);
	Out += ",\"guard_exhausted\":";
	Out += std::to_string(Summary.m_GuardExhausted);
	Out += ",\"invalid_settle\":";
	Out += std::to_string(Summary.m_InvalidSettle);
	Out += ",\"failed_actions\":";
	Out += std::to_string(Summary.m_FailedActions);
	Out += ",\"landlord_mismatch\":";
	Out += std::to_string(Summary.m_LandlordMismatch);
	Out += ",\"usable_deals\":";
	Out += std::to_string(Summary.m_UsableDeals);
	Out += ",\"first_error\":";
	JsonEscape(Out, Summary.m_FirstError);
	Out += ",\"wall_seconds\":";
	AppendDouble(Out, Summary.m_WallSeconds);
	Out += ",\"deployments\":";
	AppendDeploymentsJson(Out, Summary);
	Out += ",\"pairs\":";
	AppendPairsJson(Out, Summary);
	Out += ",\"levels\":";
	AppendLevelsJson(Out, Summary);
	Out += "}\n";
}

} // namespace doudizhu_benchmark
