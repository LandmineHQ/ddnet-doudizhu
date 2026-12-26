#include "doudizhu_benchmark.h"

#include <game/server/doudizhu/bot_nn.h>

#include <base/str.h>
#include <engine/shared/json.h>

#include <gtest/gtest.h>

#include <cmath>
#include <fstream>
#include <string>
#include <vector>

namespace
{
using namespace doudizhu_benchmark;
using namespace doudizhu;

bool JsonValid(const std::string &Text)
{
	json_value *pParsed = JsonParse(Text.c_str(), Text.size());
	if(pParsed == nullptr)
		return false;
	json_value_free(pParsed);
	return true;
}

int CountLines(const std::string &Text)
{
	int Lines = 0;
	for(char c : Text)
	{
		if(c == '\n')
			Lines++;
	}
	return Lines;
}

// Deterministic discrete signature used to check that thread scheduling does
// not change results; timings are excluded.
std::string DiscreteSignature(const SCampaignSummary &Summary)
{
	std::string Out;
	for(const SDealOutcome &Deal : Summary.m_aDeals)
	{
		Out += std::to_string(Deal.m_Deal) + ":" + std::to_string(Deal.m_RotatingSeat) + ":" +
			(Deal.m_Usable ? "1" : "0") + ":";
		for(int Deploy = 0; Deploy < 3; Deploy++)
		{
			const SHandOutcome &Hand = Deal.m_aHands[Deploy];
			Out += Hand.m_Complete ? "c" : "i";
			Out += std::to_string(Hand.m_LandlordSeat) + ",";
			Out += Hand.m_LandlordWon ? "w" : "l";
			for(int Seat = 0; Seat < 3; Seat++)
				Out += ":" + std::to_string(Hand.m_aDelta[Seat]) + "," + std::to_string(Hand.m_aDoubles[Seat]);
			for(int Level = 0; Level < 3; Level++)
			{
				const SLevelMetrics &M = Hand.m_aMetrics[Level];
				Out += "|" + std::to_string(M.m_Decisions) + "," + std::to_string(M.m_PlayDecisions) + "," +
					std::to_string(M.m_UsedSearch) + "," + std::to_string(M.m_FellBack) + "," +
					std::to_string(M.m_TotalNodes) + "," + std::to_string(M.m_TotalSimulations) + "," +
					std::to_string(M.m_TotalWorlds) + "," + std::to_string(M.m_TotalRejectedWorlds) + "," +
					std::to_string(M.m_TotalCandidates) + "," + std::to_string(M.m_MaxDecisionDepth);
			}
		}
		Out += "\n";
	}
	return Out;
}
} // namespace

TEST(DouDizhuBenchmark, StatisticsHelpers)
{
	EXPECT_DOUBLE_EQ(McNemarExact(0, 0), 1.0);
	EXPECT_DOUBLE_EQ(McNemarExact(4, 4), 1.0);
	// 10:0 exceeds the two-sided exact p = 2 * (1/2)^10.
	EXPECT_NEAR(McNemarExact(10, 0), 2.0 / 1024.0, 1e-12);
	EXPECT_NEAR(McNemarExact(6, 1), 0.125, 1e-12); // 2 * sum_{k=0}^1 C(7,k) / 2^7 = 16/128

	double Mean = 0.0, Low = 0.0, High = 0.0;
	EXPECT_FALSE(MeanCI(1.0, 1.0, 1, Mean, Low, High));
	EXPECT_TRUE(MeanCI(6.0, 20.0, 2, Mean, Low, High));
	EXPECT_DOUBLE_EQ(Mean, 3.0);
	EXPECT_GT(High, Low);

	Wilson95(0, 0, Low, High);
	EXPECT_DOUBLE_EQ(Low, 0.0);
	EXPECT_DOUBLE_EQ(High, 1.0);
	Wilson95(0, 10, Low, High);
	EXPECT_NEAR(Low, 0.0, 1e-12);
	EXPECT_GT(High, 0.0);
	EXPECT_LT(High, 0.5);
}

TEST(DouDizhuBenchmark, CoverageAndPairedRecompute)
{
	SLevelMetrics Empty;
	EXPECT_DOUBLE_EQ(MeanSearchCoverage(Empty), 0.0);
	SLevelMetrics First;
	First.m_CoverageSamples = 2;
	First.m_MeanSearchCoverage = 0.5 + 0.25;
	EXPECT_DOUBLE_EQ(MeanSearchCoverage(First), 0.375);
	SLevelMetrics Second;
	Second.m_CoverageSamples = 3;
	Second.m_MeanSearchCoverage = 3.0;
	EXPECT_DOUBLE_EQ(MeanSearchCoverage(Second), 1.0);

	SCampaignSummary Summary;
	Summary.m_Deals = 2;
	Summary.m_aDeals.resize(2);
	for(int DealIndex = 0; DealIndex < 2; DealIndex++)
	{
		SDealOutcome &Deal = Summary.m_aDeals[DealIndex];
		Deal.m_Deal = DealIndex;
		Deal.m_RotatingSeat = DealIndex;
		Deal.m_Usable = true;
		for(int Deploy = 0; Deploy < 2; Deploy++)
		{
			SHandOutcome &Hand = Deal.m_aHands[Deploy];
			Hand.m_Complete = true;
			Hand.m_LandlordSeat = DealIndex;
			Hand.m_LandlordWon = true;
			for(int Seat = 0; Seat < 3; Seat++)
			{
				Hand.m_aLevel[Seat] = Deploy == 0 && Seat == Deal.m_RotatingSeat ? 2 : 1;
				Hand.m_aDelta[Seat] = Seat == Deal.m_RotatingSeat ? 60 : -30;
				Hand.m_aDoubles[Seat] = 0;
			}
			if(Deploy == 0)
			{
				// Rotating seat is landlord in deal 0 and farmer in deal 1; its
				// level is the only expert seat in deployment E.
				Hand.m_aLevel[Deal.m_RotatingSeat] = static_cast<int>(EBotLevel::EXPERT);
				Hand.m_aMetrics[2].m_Decisions = 1;
				Hand.m_aMetrics[2].m_CoverageSamples = 1;
				Hand.m_aMetrics[2].m_MeanSearchCoverage = DealIndex == 0 ? 0.15 : 0.60;
				Hand.m_aMetrics[2].m_PlayDecisions = 1;
			}
		}
	}
	RecomputePairedSummary(Summary);
	EXPECT_EQ(Summary.m_UsableDeals, 2);
	const SLevelSummary &Expert = Summary.m_aLevels[2];
	EXPECT_EQ(Expert.m_Metrics.m_CoverageSamples, 2);
	EXPECT_NEAR(Expert.m_Metrics.m_MeanSearchCoverage, 0.75, 1e-9);
	EXPECT_NEAR(MeanSearchCoverage(Expert.m_Metrics), 0.375, 1e-9);
	EXPECT_GE(MeanSearchCoverage(Expert.m_Metrics), 0.0);
	EXPECT_LE(MeanSearchCoverage(Expert.m_Metrics), 1.0);

	std::string Raw;
	WriteRawJsonl(Summary, Raw);
	EXPECT_NE(Raw.find("\"mean_search_coverage\":0.150000"), std::string::npos) << Raw;
	EXPECT_NE(Raw.find("\"mean_search_coverage\":0.600000"), std::string::npos) << Raw;
	std::string SummaryJson;
	WriteSummaryJson(Summary, SummaryJson);
	EXPECT_NE(SummaryJson.find("\"mean_search_coverage\":0.375000"), std::string::npos);
	EXPECT_EQ(Summary.m_Pairs[0].m_Deals, 2);
}

TEST(DouDizhuBenchmark, SmallCampaignIsCompleteAndDeterministic)
{
	std::shared_ptr<const CBotNeuralModel> pPrevModel = GetGlobalExpertModel();
	std::string ModelPath;
	for(const char *pPrefix : {"", "../", "../../", "build-release/", "build/"})
	{
		std::string Candidate = std::string(pPrefix) + "data/doudizhu_ai.bin";
		std::ifstream File(Candidate, std::ios::binary);
		if(File.good())
		{
			ModelPath = Candidate;
			break;
		}
	}
	ASSERT_FALSE(ModelPath.empty()) << "missing data/doudizhu_ai.bin";
	std::string LoadErr;
	std::shared_ptr<const CBotNeuralModel> pModel = LoadExpertModelFromFile(ModelPath.c_str(), &LoadErr);
	ASSERT_NE(pModel, nullptr) << LoadErr;
	SetGlobalExpertModel(pModel);
	struct SRestoreModel
	{
		std::shared_ptr<const CBotNeuralModel> m_Prev;
		~SRestoreModel() { SetGlobalExpertModel(m_Prev); }
	} RestoreGuard{pPrevModel};

	const CBotSearchSettings Settings = ProductBenchmarkSettings();
	EXPECT_EQ(Settings.m_Worlds, 12);
	EXPECT_EQ(Settings.m_PlayoutsPerWorld, 2);
	EXPECT_EQ(Settings.m_MaxDepth, 24);
	EXPECT_EQ(Settings.m_MaxCandidates, 10);
	EXPECT_EQ(Settings.m_NodeBudget, 12000);

	const int Deals = 2;
	const SCampaignSummary Summary = RunCampaign(Deals, 1, 1, Settings);
	ASSERT_EQ(Summary.m_Deals, Deals);
	ASSERT_EQ(Summary.m_TotalHands, Deals * 3);
	EXPECT_EQ(Summary.m_CompletedHands, Deals * 3);
	EXPECT_EQ(Summary.m_UsableDeals, Deals);
	EXPECT_EQ(Summary.m_FailedActions, 0) << Summary.m_FirstError;
	EXPECT_EQ(Summary.m_InitializeFailed, 0);
	EXPECT_EQ(Summary.m_GuardExhausted, 0);
	EXPECT_EQ(Summary.m_InvalidSettle, 0);
	EXPECT_EQ(Summary.m_aDeals.size(), static_cast<size_t>(Deals));

	int LevelDecisions[3] = {};
	int LevelSearch[3] = {};
	for(const SDealOutcome &Deal : Summary.m_aDeals)
	{
		EXPECT_TRUE(Deal.m_Usable);
		ASSERT_EQ(Deal.m_RotatingSeat, Deal.m_Deal % 3);
		for(int Deploy = 0; Deploy < 3; Deploy++)
		{
			const SHandOutcome &Hand = Deal.m_aHands[Deploy];
			EXPECT_TRUE(Hand.m_Complete);
			int ExpectedLevels[3] = {};
			if(Deploy == 0)
			{
				for(int Seat = 0; Seat < 3; Seat++)
					ExpectedLevels[Seat] = Seat == Deal.m_RotatingSeat ?
						static_cast<int>(EBotLevel::EXPERT) :
						static_cast<int>(EBotLevel::ADVANCED);
			}
			else if(Deploy == 1)
				for(int Seat = 0; Seat < 3; Seat++)
					ExpectedLevels[Seat] = static_cast<int>(EBotLevel::ADVANCED);
			for(int Seat = 0; Seat < 3; Seat++)
				EXPECT_EQ(Hand.m_aLevel[Seat], ExpectedLevels[Seat]);
			for(int Level = 0; Level < 3; Level++)
			{
				const SLevelMetrics &M = Hand.m_aMetrics[Level];
				EXPECT_LE(M.m_MaxDecisionNodes, Settings.m_NodeBudget);
				if(M.m_Decisions > 0)
				{
					LevelDecisions[Level] += M.m_Decisions;
					LevelSearch[Level] += M.m_UsedSearch;
				}
			}
		}
	}
	EXPECT_GT(LevelDecisions[0], 0);
	EXPECT_GT(LevelDecisions[1], 0);
	EXPECT_GT(LevelDecisions[2], 0);
	// At least one advanced/expert hand must enter the search.
	EXPECT_GT(LevelSearch[1] + LevelSearch[2], 0);
	EXPECT_EQ(LevelSearch[0], 0) << "basic never enters the search";

	for(int PairIndex = 0; PairIndex < 3; PairIndex++)
	{
		const SPairSummary &P = Summary.m_Pairs[PairIndex];
		EXPECT_EQ(P.m_Deals, Deals);
		EXPECT_EQ(P.m_FirstWins + P.m_SecondWins - P.m_BothWon + P.m_BothLost, P.m_Deals);
		EXPECT_EQ(P.m_OnlyFirst + P.m_OnlySecond + P.m_BothWon + P.m_BothLost, P.m_Deals);
		EXPECT_EQ(P.m_Landlord.m_Hands + P.m_Farmer.m_Hands, P.m_Deals);
		EXPECT_EQ(P.m_Landlord.m_Wins + P.m_Farmer.m_Wins, P.m_FirstWins);
		EXPECT_EQ(P.m_Landlord.m_OtherWins + P.m_Farmer.m_OtherWins, P.m_SecondWins);
		EXPECT_TRUE(P.m_HasDeltaCi);
		EXPECT_FALSE(std::isnan(P.m_McnemarP));
	}

	for(int Level = 0; Level < 3; Level++)
	{
		const SLevelSummary &L = Summary.m_aLevels[Level];
		EXPECT_GT(L.m_SeatHands, 0);
		EXPECT_GE(L.m_Metrics.m_Decisions, L.m_Metrics.m_PlayDecisions);
		EXPECT_LE(L.m_Metrics.m_FellBack, L.m_Metrics.m_PlayDecisions);
		EXPECT_LE(L.m_Metrics.m_MaxDecisionNodes, Settings.m_NodeBudget);
		// The aggregate metrics must match the sum over completed hands, which
		// catches per-seat double counting of already per-hand metrics.
		long long HandDecisions = 0;
		long long HandPlayDecisions = 0;
		long long HandNodes = 0;
		for(const SDealOutcome &Deal : Summary.m_aDeals)
		{
			for(int Deploy = 0; Deploy < 3; Deploy++)
			{
				const SHandOutcome &Hand = Deal.m_aHands[Deploy];
				if(!Hand.m_Complete)
					continue;
				bool HasLevel = false;
				for(int Seat = 0; Seat < 3; Seat++)
					HasLevel = HasLevel || Hand.m_aLevel[Seat] == Level;
				if(!HasLevel)
					continue;
				HandDecisions += Hand.m_aMetrics[Level].m_Decisions;
				HandPlayDecisions += Hand.m_aMetrics[Level].m_PlayDecisions;
				HandNodes += Hand.m_aMetrics[Level].m_TotalNodes;
			}
		}
		EXPECT_EQ(L.m_Metrics.m_Decisions, HandDecisions);
		EXPECT_EQ(L.m_Metrics.m_PlayDecisions, HandPlayDecisions);
		EXPECT_EQ(L.m_Metrics.m_TotalNodes, HandNodes);
	}

	std::string Raw;
	WriteRawJsonl(Summary, Raw);
	EXPECT_EQ(CountLines(Raw), Deals * 3);
	size_t Start = 0;
	int LinesParsed = 0;
	while(Start < Raw.size())
	{
		const size_t End = Raw.find('\n', Start);
		ASSERT_NE(End, std::string::npos);
		EXPECT_TRUE(JsonValid(Raw.substr(Start, End - Start)));
		LinesParsed++;
		Start = End + 1;
	}
	EXPECT_EQ(LinesParsed, Deals * 3);
	std::string SummaryJson;
	WriteSummaryJson(Summary, SummaryJson);
	EXPECT_TRUE(JsonValid(SummaryJson));

	// Thread scheduling must not change any discrete outcome or search count.
	const SCampaignSummary Threaded = RunCampaign(Deals, 1, 2, Settings);
	EXPECT_EQ(DiscreteSignature(Summary), DiscreteSignature(Threaded));
	EXPECT_EQ(Threaded.m_UsableDeals, Deals);
}
