#include <game/server/doudizhu/bot.h>
#include <game/server/doudizhu/bot_nn.h>
#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/rules.h>
#include <game/server/doudizhu/session.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

bool IsInterrupted()
{
	return false;
}

namespace
{
using namespace doudizhu;

constexpr uint32_t HEAD_BID = 1u << 0;
constexpr uint32_t HEAD_ROB = 1u << 1;
constexpr uint32_t HEAD_REVEAL = 1u << 2;
constexpr uint32_t HEAD_DOUBLE = 1u << 3;

enum class EStage : uint32_t
{
	BID = 0,
	ROB = 1,
	REVEAL = 2,
	DOUBLE = 3,
};

struct SPrng
{
	uint64_t m_State;
	explicit SPrng(uint64_t Seed) : m_State(Seed) {}
	uint64_t Next()
	{
		uint64_t Z = (m_State += 0x9E3779B97F4A7C15ULL);
		Z = (Z ^ (Z >> 30)) * 0xBF58476D1CE4E5B9ULL;
		Z = (Z ^ (Z >> 27)) * 0x94D049BB133111EBULL;
		return Z ^ (Z >> 31);
	}
	double Unit()
	{
		return static_cast<double>(Next() >> 11) * (1.0 / 9007199254740992.0);
	}
	int Below(int Bound)
	{
		if(Bound <= 1)
			return 0;
		return static_cast<int>((Next() >> 32) % static_cast<uint64_t>(Bound));
	}
};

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
	uint64_t Seed = (static_cast<uint64_t>(Session.HandIndex()) + 1) * 0x9E3779B97F4A7C15ULL;
	Seed ^= (static_cast<uint64_t>(Session.TickCount()) + 1) * 0xBF58476D1CE4E5B9ULL;
	Seed ^= (static_cast<uint64_t>(Seat) + 1) * 0x94D049BB133111EBULL;
	Seed ^= static_cast<uint64_t>(static_cast<int>(State)) * 0xD6E8FEB86659FD93ULL;
	return Seed;
}

struct SGenConfig
{
	EStage m_Stage = EStage::DOUBLE;
	bool m_EvalVsV1 = false;
	bool m_EvalOpponentsAdv = false;
	bool m_RolloutExpert = false;
	int m_Deals = 10000;
	int m_Threads = 8;
	uint64_t m_Seed = 1000001ULL;
	uint32_t m_EnableHeads = 0;
	double m_MixAdvRatio = 0.50;
	int m_AdvWorlds = 6;
	double m_ExploreProb = 0.15;
	double m_ForceRevealProb = 0.25;
	float m_WpBonus = 0.8f;
	float m_DoubleEvMargin = 0.50f;
	float m_DoubleWpMin = 0.58f;
	float m_RevealEvMargin = 0.80f;
	float m_RevealWpMin = 0.65f;
	float m_RobEvMargin = 0.30f;
	std::string m_ModelPath;
	std::string m_BaselineModelPath;
	EBotLevel m_EvalCandLevel = EBotLevel::EXPERT;
	EBotLevel m_EvalBaseLevel = EBotLevel::EXPERT;
	std::string m_OutPath;
};

CBotSearchSettings MakePlaySettings(EBotLevel Level, int AdvWorlds)
{
	CBotSearchSettings Settings;
	if(Level == EBotLevel::ADVANCED)
	{
		Settings.m_Worlds = std::max(2, AdvWorlds);
		Settings.m_PlayoutsPerWorld = 2;
		Settings.m_MaxDepth = 20;
		Settings.m_MaxCandidates = 10;
		Settings.m_NodeBudget = std::max(3000, AdvWorlds * 1000);
		Settings.m_PassImpliesNoBeat = true;
		Settings.m_FairScheduling = false;
	}
	else
	{
		Settings.m_Worlds = 12;
		Settings.m_PlayoutsPerWorld = 2;
		Settings.m_MaxDepth = 24;
		Settings.m_MaxCandidates = 10;
		Settings.m_NodeBudget = 12000;
		Settings.m_PassImpliesNoBeat = true;
		Settings.m_FairScheduling = false;
	}
	return Settings;
}

// Offline pre-play bootstrap sampler used ONLY when a backward-induction phase
// head has not been trained yet (EnableHeads bit is 0). Produces diverse,
// realistic bidding/robbing/reveal/doubling trajectories without depending on
// any server runtime heuristic.
CBotDecision OfflinePhaseFallback(const CBotObservation &Obs, EBotLevel Level)
{
	CBotDecision D;
	D.m_Level = Level;
	D.m_Action.m_Seat = Obs.m_Seat;
	const int Strength = HandStrength(Obs.m_Hand);
	if(Obs.m_State == ESessionState::BIDDING)
	{
		D.m_Action.m_Type = EActionType::BID;
		int Want = 0;
		if(Strength >= 28)
			Want = 3;
		else if(Strength >= 20)
			Want = 2;
		else if(Strength >= 14)
			Want = 1;
		D.m_Action.m_Value = Want > Obs.m_HighestBid ? Want : 0;
		return D;
	}
	if(Obs.m_State == ESessionState::ROBBING)
	{
		const bool CanRob = Obs.m_RobEnabled && Obs.m_Seat != Obs.m_LandlordCandidate;
		D.m_Action.m_Type = (CanRob && Strength >= 23) ? EActionType::ROB : EActionType::DECLINE_ROB;
		return D;
	}
	if(Obs.m_State == ESessionState::REVEAL)
	{
		const bool CanRev = Obs.m_CanReveal && Obs.m_Seat == Obs.m_LandlordSeat;
		D.m_Action.m_Type = (CanRev && Strength >= 32) ? EActionType::REVEAL : EActionType::PASS;
		return D;
	}
	D.m_Action.m_Type = EActionType::PASS;
	return D;
}

bool PolicyWantsDouble(const CBotObservation &Obs, EBotLevel Level, uint32_t EnableHeads,
	const CBotNeuralModel *pModel, float EvMargin = 0.15f, float WpMin = 0.52f)
{
	if(!Obs.m_CanDouble || !Obs.m_FarmerDoubleEnabled || Obs.m_Seat == Obs.m_LandlordSeat)
		return false;
	if(pModel && pModel->HasPhaseModels() && (EnableHeads & HEAD_DOUBLE))
	{
		float aEv[2] = {};
		float aWp[2] = {};
		if(pModel->EvaluateDouble(Obs, aEv, aWp) &&
			std::isfinite(aEv[0]) && std::isfinite(aEv[1]) && std::isfinite(aWp[1]))
		{
			return (aEv[1] > aEv[0] + EvMargin) && (aWp[1] >= WpMin);
		}
	}
	const int Strength = HandStrength(Obs.m_Hand);
	return Strength >= 24 + (Level == EBotLevel::BASIC ? 0 : (Level == EBotLevel::ADVANCED ? 2 : 3));
}

CBotDecision PolicyPhaseAction(const CBotObservation &Obs, EBotLevel Level, uint32_t EnableHeads,
	const CBotNeuralModel *pModel, uint64_t Seed, double ExploreProb, SPrng *pExploreRng,
	float WpBonus = 0.5f, float RobEvMargin = 0.0f, float RevealEvMargin = 0.15f, float RevealWpMin = 0.55f)
{
	if(Obs.m_State == ESessionState::BIDDING)
	{
		if(pExploreRng && ExploreProb > 0.0 && pExploreRng->Unit() < ExploreProb)
		{
			int aLegal[4];
			int NumLegal = 0;
			aLegal[NumLegal++] = 0;
			for(int Bid = Obs.m_HighestBid + 1; Bid <= 3; Bid++)
				aLegal[NumLegal++] = Bid;
			CBotDecision D;
			D.m_Level = Level;
			D.m_Action.m_Seat = Obs.m_Seat;
			D.m_Action.m_Type = EActionType::BID;
			D.m_Action.m_Value = aLegal[pExploreRng->Below(NumLegal)];
			return D;
		}
		if(pModel && pModel->HasPhaseModels() && (EnableHeads & HEAD_BID))
		{
			float aEv[4] = {};
			float aWp[4] = {};
			if(pModel->EvaluateBid(Obs, aEv, aWp))
			{
				int Best = 0;
				double BestScore = -1e18;
				bool Any = false;
				for(int A = 0; A <= 3; A++)
				{
					if(A > 0 && A <= Obs.m_HighestBid)
						continue;
					const double Score = static_cast<double>(aEv[A]) +
						static_cast<double>(WpBonus) * (static_cast<double>(aWp[A]) - 0.5);
					if(!Any || Score > BestScore)
					{
						Best = A;
						BestScore = Score;
						Any = true;
					}
				}
				CBotDecision D;
				D.m_Level = Level;
				D.m_Action.m_Seat = Obs.m_Seat;
				D.m_Action.m_Type = EActionType::BID;
				D.m_Action.m_Value = Best;
				return D;
			}
		}
		return OfflinePhaseFallback(Obs, Level);
	}
	if(Obs.m_State == ESessionState::ROBBING)
	{
		if(!Obs.m_RobEnabled || Obs.m_Seat == Obs.m_LandlordCandidate)
		{
			CBotDecision D;
			D.m_Level = Level;
			D.m_Action.m_Seat = Obs.m_Seat;
			D.m_Action.m_Type = EActionType::DECLINE_ROB;
			return D;
		}
		if(pExploreRng && ExploreProb > 0.0 && pExploreRng->Unit() < ExploreProb)
		{
			CBotDecision D;
			D.m_Level = Level;
			D.m_Action.m_Seat = Obs.m_Seat;
			D.m_Action.m_Type = pExploreRng->Below(2) == 0 ? EActionType::DECLINE_ROB : EActionType::ROB;
			return D;
		}
		if(pModel && pModel->HasPhaseModels() && (EnableHeads & HEAD_ROB))
		{
			float aEv[2] = {};
			float aWp[2] = {};
			if(pModel->EvaluateRob(Obs, aEv, aWp))
			{
				const double S0 = static_cast<double>(aEv[0]) + WpBonus * (static_cast<double>(aWp[0]) - 0.5);
				const double S1 = static_cast<double>(aEv[1]) + WpBonus * (static_cast<double>(aWp[1]) - 0.5);
				CBotDecision D;
				D.m_Level = Level;
				D.m_Action.m_Seat = Obs.m_Seat;
				D.m_Action.m_Type = (S1 > S0 + RobEvMargin && aEv[1] > aEv[0] + RobEvMargin) ? EActionType::ROB : EActionType::DECLINE_ROB;
				return D;
			}
		}
		return OfflinePhaseFallback(Obs, Level);
	}
	if(Obs.m_State == ESessionState::REVEAL)
	{
		if(!Obs.m_CanReveal || Obs.m_Seat != Obs.m_LandlordSeat)
		{
			CBotDecision D;
			D.m_Level = Level;
			D.m_Action.m_Seat = Obs.m_Seat;
			D.m_Action.m_Type = EActionType::PASS;
			return D;
		}
		if(pModel && pModel->HasPhaseModels() && (EnableHeads & HEAD_REVEAL))
		{
			float aEv[2] = {};
			float aWp[2] = {};
			if(pModel->EvaluateReveal(Obs, aEv, aWp))
			{
				const double S0 = static_cast<double>(aEv[0]) + WpBonus * (static_cast<double>(aWp[0]) - 0.5);
				const double S1 = static_cast<double>(aEv[1]) + WpBonus * (static_cast<double>(aWp[1]) - 0.5);
				const bool DoReveal = (S1 > S0 + RevealEvMargin) && (aEv[1] > aEv[0] + RevealEvMargin) && (aWp[1] >= RevealWpMin);
				CBotDecision D;
				D.m_Level = Level;
				D.m_Action.m_Seat = Obs.m_Seat;
				D.m_Action.m_Type = DoReveal ? EActionType::REVEAL : EActionType::PASS;
				return D;
			}
		}
		return OfflinePhaseFallback(Obs, Level);
	}
	return OfflinePhaseFallback(Obs, Level);
}

bool ApplyDecision(CTableSession &Session, int Seat, ESessionState State, const CBotDecision &Decision)
{
	char aError[128] = "";
	switch(State)
	{
	case ESessionState::BIDDING:
		return Session.Bid(Seat, Decision.m_Action.m_Value, aError, sizeof(aError));
	case ESessionState::ROBBING:
		return Decision.m_Action.m_Type == EActionType::ROB ?
			Session.Rob(Seat, aError, sizeof(aError)) :
			Session.DeclineRob(Seat, aError, sizeof(aError));
	case ESessionState::REVEAL:
		return Decision.m_Action.m_Type == EActionType::REVEAL ?
			Session.Reveal(Seat, aError, sizeof(aError)) :
			Session.DeclineReveal(aError, sizeof(aError));
	case ESessionState::PLAYING:
		return Decision.m_Action.m_Type == EActionType::PLAY ?
			Session.Play(Seat, Decision.m_Action.m_Cards, aError, sizeof(aError)) :
			Session.Pass(Seat, aError, sizeof(aError));
	default:
		return false;
	}
}

struct SRolloutOutcome
{
	bool m_Ok = false;
	float m_Ev = 0.0f;
	float m_Wp = 0.5f;
};

// Plays a cloned session from its current state to settlement (or redeal).
// If SkipDoubleSeat >= 0, that seat will not be queried for doubling on its
// first PLAYING action (because the caller already applied the counterfactual
// double/no-double choice).
SRolloutOutcome RolloutToSettle(CTableSession Session, int FocalSeat, const EBotLevel aLevel[3],
	uint32_t EnableHeads, const CBotNeuralModel *pModel, int AdvWorlds, int SkipDoubleSeat = -1)
{
	SRolloutOutcome Out;
	bool aDoubleHandled[3] = {};
	if(SkipDoubleSeat >= 0 && SkipDoubleSeat < 3)
		aDoubleHandled[SkipDoubleSeat] = true;

	for(int Guard = 0; Guard < 2000; Guard++)
	{
		const ESessionState State = Session.State();
		if(State == ESessionState::SETTLING)
		{
			const CSettleResult &Settle = Session.SettleResult();
			if(!Settle.m_Valid)
				return Out;
			const float Base = static_cast<float>(std::max(1, Settle.m_BaseScore));
			Out.m_Ev = static_cast<float>(Settle.m_aDelta[FocalSeat]) / Base;
			const bool FocalIsLandlord = FocalSeat == Settle.m_LandlordSeat;
			const bool Won = FocalIsLandlord ? Settle.m_LandlordWon : !Settle.m_LandlordWon;
			Out.m_Wp = Won ? 1.0f : 0.0f;
			Out.m_Ok = true;
			return Out;
		}
		if(State == ESessionState::LOBBY || State == ESessionState::DEALING)
		{
			// Redeal triggered (everyone passed bidding): symmetric expectation.
			Out.m_Ok = true;
			Out.m_Ev = 0.0f;
			Out.m_Wp = 0.5f;
			return Out;
		}
		if(State == ESessionState::BOTTOM_REVEAL)
		{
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
		const CBotObservation Obs = ObservationFromSession(Session, Seat);
		const uint64_t Seed = DecisionSeed(Session, Seat, State);
		if(State == ESessionState::PLAYING)
		{
			if(!aDoubleHandled[Seat] && Obs.m_CanDouble)
			{
				aDoubleHandled[Seat] = true;
				if(PolicyWantsDouble(Obs, Level, EnableHeads, pModel))
				{
					char aErr[64] = "";
					Session.Double(Seat, aErr, sizeof(aErr));
				}
			}
			const CBotObservation PlayObs = ObservationFromSession(Session, Seat);
			const CBotDecision Decision = ChooseBotAction(PlayObs, Level, MakePlaySettings(Level, AdvWorlds), Seed);
			if(!ApplyDecision(Session, Seat, State, Decision))
				return Out;
		}
		else
		{
			const CBotDecision Decision = PolicyPhaseAction(Obs, Level, EnableHeads, pModel, Seed, 0.0, nullptr);
			if(!ApplyDecision(Session, Seat, State, Decision))
				return Out;
		}
	}
	return Out;
}

struct SSampleRecord
{
	std::vector<float> m_Data; // [feat_dim + num_actions*3 + 4]
};

int StageFeatDim(EStage Stage)
{
	switch(Stage)
	{
	case EStage::BID: return BID_FEATURE_DIM;
	case EStage::ROB: return ROB_FEATURE_DIM;
	case EStage::REVEAL: return REVEAL_FEATURE_DIM;
	case EStage::DOUBLE: return DOUBLE_FEATURE_DIM;
	default: return 0;
	}
}

int StageNumActions(EStage Stage)
{
	return Stage == EStage::BID ? 4 : 2;
}

float EstimateCurrentMult(const CBotObservation &Obs)
{
	int RobCount = 0;
	for(const CActionRecord &Rec : Obs.m_aHistory)
	{
		if(Rec.m_Type == EActionType::ROB)
			RobCount++;
	}
	const int L = Obs.m_LandlordSeat;
	const int RevealMult = (L >= 0 && L < 3 && Obs.m_aRevealed[L]) ? 2 : 1;
	const int Shift = std::min(6, RobCount + std::max(0, Obs.m_BombCount));
	const int Mult = std::min(std::max(1, Obs.m_MaxMultiplier),
		std::max(1, Obs.m_HighestBid) * (1 << Shift) * RevealMult);
	return static_cast<float>(Mult);
}

bool ProcessDeal(int Deal, const SGenConfig &Cfg, const CBotNeuralModel *pModel, SSampleRecord &OutSample)
{
	const uint64_t Seed0 = 0x517CC1B727220A95ULL + Cfg.m_Seed * 0xD6E8FEB86659FD93ULL +
		static_cast<uint64_t>(Deal) * 0x9E3779B97F4A7C15ULL;
	const uint64_t Seed1 = 0x94D049BB133111EBULL ^ ((Cfg.m_Seed + 1) * 0xBF58476D1CE4E5B9ULL) ^
		(static_cast<uint64_t>(Deal + 1) * 0x2545F4914F6CDD1DULL);
	SPrng Rng(Seed0 ^ (Seed1 * 0x9E3779B97F4A7C15ULL));

	CTableSession Session;
	uint64_t aSeed[2] = {Seed0, Seed1};
	if(!Session.Init(FastConfig(), aSeed))
		return false;
	for(int Seat = 0; Seat < 3; Seat++)
		Session.SetBot(Seat, true);
	if(!Session.TryStartFullTable())
		return false;

	const bool IsAdvMix = Rng.Unit() < Cfg.m_MixAdvRatio;
	const bool UpstreamUsesModel = (Cfg.m_EnableHeads & (HEAD_BID | HEAD_ROB)) != 0;

	const EBotLevel PrimaryLevel = Cfg.m_RolloutExpert ? EBotLevel::EXPERT : EBotLevel::ADVANCED;
	const EBotLevel MixOppLevel = Cfg.m_RolloutExpert ? EBotLevel::ADVANCED : EBotLevel::BASIC;
	EBotLevel aLevel[3] = {PrimaryLevel, PrimaryLevel, PrimaryLevel};
	int FocalSeat = Deal % 3;
	if(IsAdvMix)
	{
		aLevel[0] = MixOppLevel;
		aLevel[1] = MixOppLevel;
		aLevel[2] = MixOppLevel;
		aLevel[FocalSeat] = PrimaryLevel;
	}

	const int TargetBidPos = Deal % 3;
	const int TargetRobTurn = Deal % 2;
	const int TargetFarmerIdx = Deal % 2; // 0=LDown, 1=LUp
	const bool ForceRevealForDouble = (Cfg.m_Stage == EStage::DOUBLE) && (Rng.Unit() < Cfg.m_ForceRevealProb);

	int BidStep = 0;
	int RobStep = 0;
	bool aDoubleChecked[3] = {};
	bool ConfiguredDoubleRoles = false;

	const int FeatDim = StageFeatDim(Cfg.m_Stage);
	const int NumActions = StageNumActions(Cfg.m_Stage);
	std::vector<float> Feat(static_cast<size_t>(FeatDim), 0.0f);
	float aEv[4] = {};
	float aWp[4] = {};
	float aLegal[4] = {};
	float aMeta[4] = {};

	auto PackSample = [&]() {
		OutSample.m_Data.clear();
		OutSample.m_Data.reserve(static_cast<size_t>(FeatDim + NumActions * 3 + 4));
		OutSample.m_Data.insert(OutSample.m_Data.end(), Feat.begin(), Feat.end());
		for(int A = 0; A < NumActions; A++)
			OutSample.m_Data.push_back(aEv[A]);
		for(int A = 0; A < NumActions; A++)
			OutSample.m_Data.push_back(aWp[A]);
		for(int A = 0; A < NumActions; A++)
			OutSample.m_Data.push_back(aLegal[A]);
		for(int M = 0; M < 4; M++)
			OutSample.m_Data.push_back(aMeta[M]);
	};

	for(int Guard = 0; Guard < 500; Guard++)
	{
		const ESessionState State = Session.State();
		if(State == ESessionState::LOBBY || State == ESessionState::SETTLING)
			return false;
		if(State == ESessionState::DEALING)
		{
			BidStep = 0;
			RobStep = 0;
			Session.Tick();
			continue;
		}
		if(State == ESessionState::BOTTOM_REVEAL)
		{
			if(Cfg.m_Stage == EStage::BID || Cfg.m_Stage == EStage::ROB)
				return false;
			if(Cfg.m_Stage == EStage::DOUBLE && !UpstreamUsesModel && IsAdvMix && !ConfiguredDoubleRoles)
			{
				const int L = Session.LandlordSeat();
				if(L >= 0 && L < 3)
				{
					const int DesiredFarmer = (L + 1 + TargetFarmerIdx) % 3;
					aLevel[0] = MixOppLevel;
					aLevel[1] = MixOppLevel;
					aLevel[2] = MixOppLevel;
					aLevel[DesiredFarmer] = PrimaryLevel;
					FocalSeat = DesiredFarmer;
					ConfiguredDoubleRoles = true;
				}
			}
			Session.Tick();
			continue;
		}
		if(Cfg.m_Stage == EStage::BID && State != ESessionState::BIDDING)
			return false;
		if(Cfg.m_Stage == EStage::ROB && State != ESessionState::BIDDING && State != ESessionState::ROBBING)
			return false;
		if(Cfg.m_Stage == EStage::REVEAL && State == ESessionState::PLAYING)
			return false;
		const int Seat = Session.ActingSeat();
		if(Seat < 0)
		{
			Session.Tick();
			continue;
		}
		const CBotObservation Obs = ObservationFromSession(Session, Seat);
		const uint64_t Seed = DecisionSeed(Session, Seat, State);

		if(Cfg.m_Stage == EStage::BID && State == ESessionState::BIDDING)
		{
			const bool Hit = UpstreamUsesModel ? (Seat == FocalSeat) : (BidStep == TargetBidPos);
			if(Hit)
			{
				if(!UpstreamUsesModel && IsAdvMix)
				{
					aLevel[0] = MixOppLevel;
					aLevel[1] = MixOppLevel;
					aLevel[2] = MixOppLevel;
					aLevel[Seat] = PrimaryLevel;
					FocalSeat = Seat;
				}
				ExtractBidFeatures(Obs, Feat.data());
				const CBotDecision BaseDec = OfflinePhaseFallback(Obs, PrimaryLevel);
				aMeta[0] = IsAdvMix ? 1.0f : 0.0f;
				aMeta[1] = static_cast<float>(BaseDec.m_Action.m_Value);
				aMeta[2] = static_cast<float>(HandStrength(Obs.m_Hand));
				aMeta[3] = static_cast<float>(std::max(1, Obs.m_HighestBid));

				for(int A = 0; A < 4; A++)
				{
					if(A > 0 && A <= Obs.m_HighestBid)
					{
						aLegal[A] = 0.0f;
						aEv[A] = 0.0f;
						aWp[A] = 0.5f;
						continue;
					}
					aLegal[A] = 1.0f;
					CTableSession Branch = Session;
					char aErr[64] = "";
					if(!Branch.Bid(Seat, A, aErr, sizeof(aErr)))
						return false;
					const SRolloutOutcome Res = RolloutToSettle(std::move(Branch), Seat, aLevel,
						Cfg.m_EnableHeads, pModel, Cfg.m_AdvWorlds);
					if(!Res.m_Ok)
						return false;
					aEv[A] = Res.m_Ev;
					aWp[A] = Res.m_Wp;
				}
				PackSample();
				return true;
			}
			const CBotDecision Dec = PolicyPhaseAction(Obs, aLevel[Seat], Cfg.m_EnableHeads, pModel,
				Seed, Cfg.m_ExploreProb, &Rng);
			if(!ApplyDecision(Session, Seat, State, Dec))
				return false;
			BidStep++;
			continue;
		}

		if(Cfg.m_Stage == EStage::ROB && State == ESessionState::ROBBING)
		{
			const bool Hit = UpstreamUsesModel ? (Seat == FocalSeat) : (RobStep == TargetRobTurn);
			if(Hit && Obs.m_RobEnabled && Seat != Obs.m_LandlordCandidate)
			{
				if(!UpstreamUsesModel && IsAdvMix)
				{
					aLevel[0] = MixOppLevel;
					aLevel[1] = MixOppLevel;
					aLevel[2] = MixOppLevel;
					aLevel[Seat] = PrimaryLevel;
					FocalSeat = Seat;
				}
				ExtractRobFeatures(Obs, Feat.data());
				const CBotDecision BaseDec = OfflinePhaseFallback(Obs, PrimaryLevel);
				aMeta[0] = IsAdvMix ? 1.0f : 0.0f;
				aMeta[1] = BaseDec.m_Action.m_Type == EActionType::ROB ? 1.0f : 0.0f;
				aMeta[2] = static_cast<float>(HandStrength(Obs.m_Hand));
				aMeta[3] = EstimateCurrentMult(Obs);

				for(int A = 0; A < 2; A++)
				{
					aLegal[A] = 1.0f;
					CTableSession Branch = Session;
					char aErr[64] = "";
					const bool Ok = (A == 1) ? Branch.Rob(Seat, aErr, sizeof(aErr)) :
						Branch.DeclineRob(Seat, aErr, sizeof(aErr));
					if(!Ok)
						return false;
					const SRolloutOutcome Res = RolloutToSettle(std::move(Branch), Seat, aLevel,
						Cfg.m_EnableHeads, pModel, Cfg.m_AdvWorlds);
					if(!Res.m_Ok)
						return false;
					aEv[A] = Res.m_Ev;
					aWp[A] = Res.m_Wp;
				}
				PackSample();
				return true;
			}
			const CBotDecision Dec = PolicyPhaseAction(Obs, aLevel[Seat], Cfg.m_EnableHeads, pModel,
				Seed, Cfg.m_ExploreProb, &Rng);
			if(!ApplyDecision(Session, Seat, State, Dec))
				return false;
			RobStep++;
			continue;
		}

		if(Cfg.m_Stage == EStage::REVEAL && State == ESessionState::REVEAL)
		{
			if(UpstreamUsesModel && IsAdvMix && Seat != FocalSeat)
				return false;
			if(!UpstreamUsesModel && IsAdvMix)
			{
				aLevel[0] = MixOppLevel;
				aLevel[1] = MixOppLevel;
				aLevel[2] = MixOppLevel;
				aLevel[Seat] = PrimaryLevel;
				FocalSeat = Seat;
			}
			if(!Obs.m_CanReveal)
				return false;
			ExtractRevealFeatures(Obs, Feat.data());
			const CBotDecision BaseDec = OfflinePhaseFallback(Obs, PrimaryLevel);
			aMeta[0] = IsAdvMix ? 1.0f : 0.0f;
			aMeta[1] = BaseDec.m_Action.m_Type == EActionType::REVEAL ? 1.0f : 0.0f;
			aMeta[2] = static_cast<float>(HandStrength(Obs.m_Hand));
			aMeta[3] = EstimateCurrentMult(Obs);

			for(int A = 0; A < 2; A++)
			{
				aLegal[A] = 1.0f;
				CTableSession Branch = Session;
				char aErr[64] = "";
				const bool Ok = (A == 1) ? Branch.Reveal(Seat, aErr, sizeof(aErr)) :
					Branch.DeclineReveal(aErr, sizeof(aErr));
				if(!Ok)
					return false;
				const SRolloutOutcome Res = RolloutToSettle(std::move(Branch), Seat, aLevel,
					Cfg.m_EnableHeads, pModel, Cfg.m_AdvWorlds);
				if(!Res.m_Ok)
					return false;
				aEv[A] = Res.m_Ev;
				aWp[A] = Res.m_Wp;
			}
			PackSample();
			return true;
		}

		if(Cfg.m_Stage == EStage::DOUBLE && State == ESessionState::PLAYING)
		{
			const int L = Session.LandlordSeat();
			const int DesiredFarmer = (L + 1 + TargetFarmerIdx) % 3;
			const bool IsTargetFarmer = UpstreamUsesModel ?
				(Seat == FocalSeat && Seat != L) :
				(Seat == DesiredFarmer);
			if(UpstreamUsesModel && FocalSeat == L)
				return false;
			if(IsTargetFarmer && Obs.m_CanDouble && !aDoubleChecked[Seat])
			{
				ExtractDoubleFeatures(Obs, Feat.data());
				aMeta[0] = IsAdvMix ? 1.0f : 0.0f;
				aMeta[1] = HandStrength(Obs.m_Hand) >= 27 ? 1.0f : 0.0f;
				aMeta[2] = static_cast<float>(HandStrength(Obs.m_Hand));
				aMeta[3] = EstimateCurrentMult(Obs);

				for(int A = 0; A < 2; A++)
				{
					aLegal[A] = 1.0f;
					CTableSession Branch = Session;
					if(A == 1)
					{
						char aErr[64] = "";
						if(!Branch.Double(Seat, aErr, sizeof(aErr)))
							return false;
					}
					const SRolloutOutcome Res = RolloutToSettle(std::move(Branch), Seat, aLevel,
						Cfg.m_EnableHeads, pModel, Cfg.m_AdvWorlds, Seat);
					if(!Res.m_Ok)
						return false;
					aEv[A] = Res.m_Ev;
					aWp[A] = Res.m_Wp;
				}
				PackSample();
				return true;
			}
		}

		// Advance session towards target stage.
		if(State == ESessionState::REVEAL && ForceRevealForDouble && Obs.m_CanReveal)
		{
			char aErr[64] = "";
			if(!Session.Reveal(Seat, aErr, sizeof(aErr)))
				return false;
			continue;
		}
		if(State == ESessionState::PLAYING)
		{
			if(!aDoubleChecked[Seat] && Obs.m_CanDouble)
			{
				aDoubleChecked[Seat] = true;
				if(PolicyWantsDouble(Obs, aLevel[Seat], Cfg.m_EnableHeads, pModel))
				{
					char aErr[64] = "";
					Session.Double(Seat, aErr, sizeof(aErr));
				}
			}
			const CBotObservation PlayObs = ObservationFromSession(Session, Seat);
			const CBotDecision Dec = ChooseBotAction(PlayObs, aLevel[Seat],
				MakePlaySettings(aLevel[Seat], Cfg.m_AdvWorlds), Seed);
			if(!ApplyDecision(Session, Seat, State, Dec))
				return false;
		}
		else
		{
			const double Explore = (State == ESessionState::BIDDING && Cfg.m_Stage != EStage::BID) ?
				Cfg.m_ExploreProb :
				0.0;
			const CBotDecision Dec = PolicyPhaseAction(Obs, aLevel[Seat], Cfg.m_EnableHeads, pModel,
				Seed, Explore, Explore > 0.0 ? &Rng : nullptr);
			if(!ApplyDecision(Session, Seat, State, Dec))
				return false;
			if(State == ESessionState::BIDDING)
				BidStep++;
			else if(State == ESessionState::ROBBING)
				RobStep++;
		}
	}
	return false;
}

uint32_t ParseEnableHeads(const char *pStr)
{
	if(!pStr || pStr[0] == '\0' || std::strcmp(pStr, "none") == 0)
		return 0;
	if(std::strcmp(pStr, "all") == 0)
		return HEAD_BID | HEAD_ROB | HEAD_REVEAL | HEAD_DOUBLE;
	uint32_t Mask = 0;
	std::string S(pStr);
	size_t Pos = 0;
	while(Pos < S.size())
	{
		size_t Comma = S.find(',', Pos);
		std::string Tok = Comma == std::string::npos ? S.substr(Pos) : S.substr(Pos, Comma - Pos);
		if(Tok == "bid")
			Mask |= HEAD_BID;
		else if(Tok == "rob")
			Mask |= HEAD_ROB;
		else if(Tok == "reveal")
			Mask |= HEAD_REVEAL;
		else if(Tok == "double")
			Mask |= HEAD_DOUBLE;
		if(Comma == std::string::npos)
			break;
		Pos = Comma + 1;
	}
	return Mask;
}

const char *StageName(EStage Stage)
{
	switch(Stage)
	{
	case EStage::BID: return "bid";
	case EStage::ROB: return "rob";
	case EStage::REVEAL: return "reveal";
	case EStage::DOUBLE: return "double";
	default: return "unknown";
	}
}

struct SEvalHand
{
	bool m_Ok = false;
	int m_Landlord = -1;
	bool m_Won = false;
	int m_Delta = 0;
	int m_Bid = -1;
	int m_Rob = 0;
	int m_Reveal = 0;
	int m_Double = 0;
};

SEvalHand PlayEvalArm(const uint64_t aSeed[2], int FocalSeat, const EBotLevel aLevel[3],
	const uint32_t aEnableHeads[3], const CBotNeuralModel *pModel, const SGenConfig &Cfg)
{
	SEvalHand Out;
	CTableSession Session;
	if(!Session.Init(FastConfig(), aSeed))
		return Out;
	for(int S = 0; S < 3; S++)
		Session.SetBot(S, true);
	if(!Session.TryStartFullTable())
		return Out;

	bool aDoubleHandled[3] = {};
	for(int Guard = 0; Guard < 4000; Guard++)
	{
		const ESessionState State = Session.State();
		if(State == ESessionState::SETTLING)
		{
			const CSettleResult &Settle = Session.SettleResult();
			if(!Settle.m_Valid)
				return Out;
			Out.m_Ok = true;
			Out.m_Landlord = Settle.m_LandlordSeat;
			const bool IsLL = FocalSeat == Settle.m_LandlordSeat;
			Out.m_Won = IsLL ? Settle.m_LandlordWon : !Settle.m_LandlordWon;
			Out.m_Delta = Settle.m_aDelta[FocalSeat];
			return Out;
		}
		if(State == ESessionState::LOBBY)
			return Out;
		if(State == ESessionState::DEALING)
		{
			Out.m_Bid = -1;
			Out.m_Rob = 0;
			Out.m_Reveal = 0;
			Out.m_Double = 0;
			for(int S = 0; S < 3; S++)
				aDoubleHandled[S] = false;
			Session.Tick();
			continue;
		}
		if(State == ESessionState::BOTTOM_REVEAL)
		{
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
		const uint32_t Heads = aEnableHeads[Seat];
		const CBotObservation Obs = ObservationFromSession(Session, Seat);
		const uint64_t Seed = DecisionSeed(Session, Seat, State);
		if(State == ESessionState::PLAYING)
		{
			if(!aDoubleHandled[Seat] && Obs.m_CanDouble)
			{
				aDoubleHandled[Seat] = true;
				if(PolicyWantsDouble(Obs, Level, Heads, pModel, Cfg.m_DoubleEvMargin, Cfg.m_DoubleWpMin))
				{
					char aErr[64] = "";
					if(Session.Double(Seat, aErr, sizeof(aErr)) && Seat == FocalSeat)
						Out.m_Double++;
				}
			}
			const CBotObservation PlayObs = ObservationFromSession(Session, Seat);
			const CBotDecision Dec = ChooseBotAction(PlayObs, Level, MakePlaySettings(Level, Cfg.m_AdvWorlds), Seed);
			if(!ApplyDecision(Session, Seat, State, Dec))
				return Out;
		}
		else
		{
			const CBotDecision Dec = PolicyPhaseAction(Obs, Level, Heads, pModel, Seed, 0.0, nullptr,
				Cfg.m_WpBonus, Cfg.m_RobEvMargin, Cfg.m_RevealEvMargin, Cfg.m_RevealWpMin);
			if(!ApplyDecision(Session, Seat, State, Dec))
				return Out;
			if(Seat == FocalSeat)
			{
				if(State == ESessionState::BIDDING)
					Out.m_Bid = Dec.m_Action.m_Value;
				else if(State == ESessionState::ROBBING && Dec.m_Action.m_Type == EActionType::ROB)
					Out.m_Rob++;
				else if(State == ESessionState::REVEAL && Dec.m_Action.m_Type == EActionType::REVEAL)
					Out.m_Reveal++;
			}
		}
	}
	return Out;
}

int RunEvalVsV1(const SGenConfig &Cfg, const CBotNeuralModel *pModel)
{
	const uint64_t Master0 = 0x0F1E2D3C4B5A6978ULL + Cfg.m_Seed * 0xD6E8FEB86659FD93ULL;
	const uint64_t Master1 = 0x8877665544332211ULL ^ ((Cfg.m_Seed + 1) * 0x94D049BB133111EBULL);
	std::vector<SEvalHand> ArmP2(static_cast<size_t>(Cfg.m_Deals));
	std::vector<SEvalHand> ArmP1(static_cast<size_t>(Cfg.m_Deals));
	std::atomic<int> NextDeal{0};

	const auto Start = std::chrono::steady_clock::now();
	std::vector<std::thread> Threads;
	for(int T = 0; T < Cfg.m_Threads; T++)
	{
		Threads.emplace_back([&]() {
			while(true)
			{
				const int Deal = NextDeal.fetch_add(1);
				if(Deal >= Cfg.m_Deals)
					break;
				const uint64_t aSeed[2] = {
					Master0 + static_cast<uint64_t>(Deal) * 0x9E3779B97F4A7C15ULL,
					Master1 ^ (static_cast<uint64_t>(Deal) + 1) * 0xD6E8FEB86659FD93ULL,
				};
				const int Focal = Deal % 3;
				EBotLevel aLevel[3] = {
					Cfg.m_EvalOpponentsAdv ? EBotLevel::ADVANCED : EBotLevel::EXPERT,
					Cfg.m_EvalOpponentsAdv ? EBotLevel::ADVANCED : EBotLevel::EXPERT,
					Cfg.m_EvalOpponentsAdv ? EBotLevel::ADVANCED : EBotLevel::EXPERT,
				};
				aLevel[Focal] = EBotLevel::EXPERT;
				uint32_t aHeadsP2[3] = {0, 0, 0};
				aHeadsP2[Focal] = Cfg.m_EnableHeads;
				uint32_t aHeadsP1[3] = {0, 0, 0};
				ArmP2[static_cast<size_t>(Deal)] = PlayEvalArm(aSeed, Focal, aLevel, aHeadsP2, pModel, Cfg);
				ArmP1[static_cast<size_t>(Deal)] = PlayEvalArm(aSeed, Focal, aLevel, aHeadsP1, pModel, Cfg);
			}
		});
	}
	for(auto &Th : Threads)
		Th.join();
	const double Wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - Start).count();

	int N = 0, W2 = 0, W1 = 0, O2 = 0, O1 = 0, LL2 = 0, LL1 = 0, DiffLL = 0;
	int Bids2[4] = {}, Robs2 = 0, Revs2 = 0, Dbls2 = 0;
	double D2Sum = 0.0, D1Sum = 0.0, DiffSum = 0.0, DiffSqSum = 0.0;
	double SameDiffSum = 0.0, DiffLLDiffSum = 0.0;
	int SameN = 0, SameW2 = 0, SameW1 = 0, DiffW2 = 0, DiffW1 = 0;
	for(int i = 0; i < Cfg.m_Deals; i++)
	{
		const SEvalHand &A = ArmP2[static_cast<size_t>(i)];
		const SEvalHand &B = ArmP1[static_cast<size_t>(i)];
		if(!A.m_Ok || !B.m_Ok)
			continue;
		N++;
		if(A.m_Won) W2++;
		if(B.m_Won) W1++;
		if(A.m_Won && !B.m_Won) O2++;
		if(!A.m_Won && B.m_Won) O1++;
		if(A.m_Landlord == (i % 3)) LL2++;
		if(B.m_Landlord == (i % 3)) LL1++;
		if(A.m_Bid >= 0 && A.m_Bid <= 3) Bids2[A.m_Bid]++;
		Robs2 += A.m_Rob;
		Revs2 += A.m_Reveal;
		Dbls2 += A.m_Double;
		D2Sum += A.m_Delta;
		D1Sum += B.m_Delta;
		const double Diff = static_cast<double>(A.m_Delta - B.m_Delta);
		DiffSum += Diff;
		DiffSqSum += Diff * Diff;
		if(A.m_Landlord == B.m_Landlord)
		{
			SameN++;
			if(A.m_Won) SameW2++;
			if(B.m_Won) SameW1++;
			SameDiffSum += Diff;
		}
		else
		{
			DiffLL++;
			if(A.m_Won) DiffW2++;
			if(B.m_Won) DiffW1++;
			DiffLLDiffSum += Diff;
		}
	}
	const double MeanDiff = N > 0 ? DiffSum / N : 0.0;
	const double Var = N > 1 ? (DiffSqSum - DiffSum * DiffSum / N) / (N - 1) : 0.0;
	const double Se = N > 1 ? std::sqrt(std::max(0.0, Var) / N) : 0.0;
	std::printf("[p2-eval] opps=%s heads=0x%x deals=%d/%d wall=%.2fs\n",
		Cfg.m_EvalOpponentsAdv ? "2xADV" : "2xEXPERT_v1", Cfg.m_EnableHeads, N, Cfg.m_Deals, Wall);
	std::printf("[p2-eval] ALL:  P2=%d/%d (%.2f%%) vs P1=%d/%d (%.2f%%) diff=%+.2fpp disc=%d:%d "
				"delta_P2=%+.2f delta_P1=%+.2f delta_diff=%+.2f CI95=[%+.2f,%+.2f]\n",
		W2, N, 100.0 * W2 / std::max(1, N), W1, N, 100.0 * W1 / std::max(1, N),
		100.0 * (W2 - W1) / std::max(1, N), O2, O1,
		D2Sum / std::max(1, N), D1Sum / std::max(1, N), MeanDiff,
		MeanDiff - 1.959964 * Se, MeanDiff + 1.959964 * Se);
	std::printf("[p2-eval] SAME: n=%d P2=%.2f%% P1=%.2f%% delta_diff=%+.2f | DIFF: n=%d P2=%.2f%% P1=%.2f%% delta_diff=%+.2f\n",
		SameN, 100.0 * SameW2 / std::max(1, SameN), 100.0 * SameW1 / std::max(1, SameN),
		SameDiffSum / std::max(1, SameN),
		DiffLL, 100.0 * DiffW2 / std::max(1, DiffLL), 100.0 * DiffW1 / std::max(1, DiffLL),
		DiffLLDiffSum / std::max(1, DiffLL));
	std::printf("[p2-eval] P2_acts: ll=%d (P1=%d) bids=[%d,%d,%d,%d] robs=%d reveals=%d doubles=%d\n",
		LL2, LL1, Bids2[0], Bids2[1], Bids2[2], Bids2[3], Robs2, Revs2, Dbls2);
	return 0;
}
struct SEvalModelArm
{
	bool m_Ok = false;
	int m_Landlord = -1;
	bool m_Won = false;
	int m_Delta = 0;
	int m_CandDecisions = 0;
	std::vector<double> m_CandPlayMs;
};

SEvalModelArm PlayModelBenchArm(const uint64_t aSeed[2], int FocalSeat,
	const std::shared_ptr<const CBotNeuralModel> aSeatModel[3], const EBotLevel aLevel[3],
	bool MeasureFocalLatency)
{
	SEvalModelArm Out;
	CTableSession Session;
	if(!Session.Init(FastConfig(), aSeed))
		return Out;
	for(int S = 0; S < 3; S++)
		Session.SetBot(S, true);
	if(!Session.TryStartFullTable())
		return Out;

	bool aDoubleHandled[3] = {};
	for(int Guard = 0; Guard < 4000; Guard++)
	{
		const ESessionState State = Session.State();
		if(State == ESessionState::SETTLING)
		{
			const CSettleResult &Settle = Session.SettleResult();
			if(!Settle.m_Valid)
				return Out;
			Out.m_Ok = true;
			Out.m_Landlord = Settle.m_LandlordSeat;
			const bool IsLL = FocalSeat == Settle.m_LandlordSeat;
			Out.m_Won = IsLL ? Settle.m_LandlordWon : !Settle.m_LandlordWon;
			Out.m_Delta = Settle.m_aDelta[FocalSeat];
			return Out;
		}
		if(State == ESessionState::LOBBY)
			return Out;
		if(State == ESessionState::DEALING)
		{
			for(int S = 0; S < 3; S++)
				aDoubleHandled[S] = false;
			Session.Tick();
			continue;
		}
		if(State == ESessionState::BOTTOM_REVEAL)
		{
			Session.Tick();
			continue;
		}
		const int Seat = Session.ActingSeat();
		if(Seat < 0)
		{
			Session.Tick();
			continue;
		}
		SetThreadLocalExpertModel(aSeatModel[Seat]);
		const CBotObservation Obs = ObservationFromSession(Session, Seat);
		const uint64_t Seed = DecisionSeed(Session, Seat, State);
		if(State == ESessionState::PLAYING && !aDoubleHandled[Seat] && Obs.m_CanDouble)
		{
			aDoubleHandled[Seat] = true;
			if(BotWantsToDouble(Obs, aLevel[Seat]))
			{
				char aErr[64] = "";
				Session.Double(Seat, aErr, sizeof(aErr));
			}
		}
		const CBotObservation ActObs = ObservationFromSession(Session, Seat);
		const auto T0 = std::chrono::steady_clock::now();
		const CBotDecision Dec = ChooseBotAction(ActObs, aLevel[Seat], CBotSearchSettings(), Seed);
		const double ElapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - T0).count();
		if(MeasureFocalLatency && Seat == FocalSeat && State == ESessionState::PLAYING)
		{
			Out.m_CandDecisions++;
			Out.m_CandPlayMs.push_back(ElapsedMs);
		}
		if(!ApplyDecision(Session, Seat, State, Dec))
			return Out;
	}
	return Out;
}

int RunEvalVsModel(const SGenConfig &Cfg, const std::shared_ptr<const CBotNeuralModel> &pCand,
	const std::shared_ptr<const CBotNeuralModel> &pBase)
{
	const uint64_t Master0 = 0x13579BDF2468ACE0ULL + Cfg.m_Seed * 0xD6E8FEB86659FD93ULL;
	const uint64_t Master1 = 0xFEDCBA9876543210ULL ^ ((Cfg.m_Seed + 1) * 0x94D049BB133111EBULL);
	std::vector<SEvalModelArm> ArmCand(static_cast<size_t>(Cfg.m_Deals));
	std::vector<SEvalModelArm> ArmBase(static_cast<size_t>(Cfg.m_Deals));
	std::atomic<int> NextDeal{0};

	const auto Start = std::chrono::steady_clock::now();
	std::vector<std::thread> Threads;
	for(int T = 0; T < Cfg.m_Threads; T++)
	{
		Threads.emplace_back([&]() {
			while(true)
			{
				const int Deal = NextDeal.fetch_add(1);
				if(Deal >= Cfg.m_Deals)
					break;
				const uint64_t aSeed[2] = {
					Master0 + static_cast<uint64_t>(Deal) * 0x9E3779B97F4A7C15ULL,
					Master1 ^ (static_cast<uint64_t>(Deal) + 1) * 0xD6E8FEB86659FD93ULL,
				};
				const int Focal = Deal % 3;
				std::shared_ptr<const CBotNeuralModel> aModCand[3] = {pBase, pBase, pBase};
				aModCand[Focal] = pCand;
				EBotLevel aLvlCand[3] = {Cfg.m_EvalBaseLevel, Cfg.m_EvalBaseLevel, Cfg.m_EvalBaseLevel};
				aLvlCand[Focal] = Cfg.m_EvalCandLevel;

				std::shared_ptr<const CBotNeuralModel> aModBase[3] = {pBase, pBase, pBase};
				EBotLevel aLvlBase[3] = {Cfg.m_EvalBaseLevel, Cfg.m_EvalBaseLevel, Cfg.m_EvalBaseLevel};

				ArmCand[static_cast<size_t>(Deal)] = PlayModelBenchArm(aSeed, Focal, aModCand, aLvlCand, true);
				ArmBase[static_cast<size_t>(Deal)] = PlayModelBenchArm(aSeed, Focal, aModBase, aLvlBase, false);
			}
			SetThreadLocalExpertModel(nullptr);
		});
	}
	for(auto &Th : Threads)
		Th.join();
	const double Wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - Start).count();

	int N = 0, WC = 0, WB = 0, OC = 0, OB = 0;
	int LLC = 0, LLB = 0, LLN = 0, FMC = 0, FMB = 0, FMN = 0;
	double DCSum = 0.0, DBSum = 0.0, DiffSum = 0.0, DiffSqSum = 0.0;
	std::vector<double> AllMs;
	for(int i = 0; i < Cfg.m_Deals; i++)
	{
		const SEvalModelArm &C = ArmCand[static_cast<size_t>(i)];
		const SEvalModelArm &B = ArmBase[static_cast<size_t>(i)];
		if(!C.m_Ok || !B.m_Ok)
			continue;
		N++;
		if(C.m_Won) WC++;
		if(B.m_Won) WB++;
		if(C.m_Won && !B.m_Won) OC++;
		if(!C.m_Won && B.m_Won) OB++;
		if(C.m_Landlord == (i % 3))
		{
			LLN++;
			if(C.m_Won) LLC++;
		}
		else
		{
			FMN++;
			if(C.m_Won) FMC++;
		}
		if(B.m_Landlord == (i % 3))
		{
			if(B.m_Won) LLB++;
		}
		else
		{
			if(B.m_Won) FMB++;
		}
		DCSum += C.m_Delta;
		DBSum += B.m_Delta;
		const double Diff = static_cast<double>(C.m_Delta - B.m_Delta);
		DiffSum += Diff;
		DiffSqSum += Diff * Diff;
		AllMs.insert(AllMs.end(), C.m_CandPlayMs.begin(), C.m_CandPlayMs.end());
	}
	std::sort(AllMs.begin(), AllMs.end());
	auto Pct = [&](double Q) -> double {
		if(AllMs.empty()) return 0.0;
		const size_t Idx = std::min(AllMs.size() - 1, static_cast<size_t>(Q * static_cast<double>(AllMs.size() - 1)));
		return AllMs[Idx];
	};
	const double MeanDiff = N > 0 ? DiffSum / N : 0.0;
	const double Var = N > 1 ? (DiffSqSum - DiffSum * DiffSum / N) / (N - 1) : 0.0;
	const double Se = N > 1 ? std::sqrt(std::max(0.0, Var) / N) : 0.0;
	std::printf("[model-bench] cand=%s(v%d) vs base=%s(v%d) deals=%d/%d wall=%.2fs\n",
		BotLevelName(Cfg.m_EvalCandLevel), pCand->FormatVersion(),
		BotLevelName(Cfg.m_EvalBaseLevel), pBase->FormatVersion(), N, Cfg.m_Deals, Wall);
	std::printf("[model-bench] WIN: cand=%d/%d (%.2f%%) vs base=%d/%d (%.2f%%) diff=%+.2fpp disc=%d:%d | LL=%d/%d(base=%d) FM=%d/%d(base=%d)\n",
		WC, N, 100.0 * WC / std::max(1, N), WB, N, 100.0 * WB / std::max(1, N),
		100.0 * (WC - WB) / std::max(1, N), OC, OB, LLC, LLN, LLB, FMC, FMN, FMB);
	std::printf("[model-bench] DELTA: cand=%+.2f base=%+.2f diff=%+.2f CI95=[%+.2f,%+.2f]\n",
		DCSum / std::max(1, N), DBSum / std::max(1, N), MeanDiff,
		MeanDiff - 1.959964 * Se, MeanDiff + 1.959964 * Se);
	std::printf("[model-bench] PLAY_MS (cand, n=%zu): p50=%.2fms p95=%.2fms p99=%.2fms max=%.2fms\n",
		AllMs.size(), Pct(0.50), Pct(0.95), Pct(0.99), Pct(1.0));
	return 0;
}

EBotLevel ParseBotLevelArg(const char *pVal)
{
	if(std::strcmp(pVal, "basic") == 0) return EBotLevel::BASIC;
	if(std::strcmp(pVal, "advanced") == 0) return EBotLevel::ADVANCED;
	return EBotLevel::EXPERT;
}
} // namespace

int main(int argc, char **argv)
{
	SGenConfig Cfg;
	for(int i = 1; i < argc; i++)
	{
		const char *pOpt = argv[i];
		if(std::strcmp(pOpt, "--eval-vs-v1") == 0)
		{
			Cfg.m_EvalVsV1 = true;
			continue;
		}
		if(std::strcmp(pOpt, "--eval-adv-opps") == 0)
		{
			Cfg.m_EvalOpponentsAdv = true;
			continue;
		}
		if(std::strcmp(pOpt, "--rollout-expert") == 0)
		{
			Cfg.m_RolloutExpert = true;
			continue;
		}
		if(i + 1 >= argc)
		{
			std::fprintf(stderr, "missing value for %s\n", pOpt);
			return 2;
		}
		const char *pVal = argv[++i];
		if(std::strcmp(pOpt, "--stage") == 0)
		{
			if(std::strcmp(pVal, "bid") == 0) Cfg.m_Stage = EStage::BID;
			else if(std::strcmp(pVal, "rob") == 0) Cfg.m_Stage = EStage::ROB;
			else if(std::strcmp(pVal, "reveal") == 0) Cfg.m_Stage = EStage::REVEAL;
			else if(std::strcmp(pVal, "double") == 0) Cfg.m_Stage = EStage::DOUBLE;
			else
			{
				std::fprintf(stderr, "unknown stage: %s\n", pVal);
				return 2;
			}
		}
		else if(std::strcmp(pOpt, "--deals") == 0)
			Cfg.m_Deals = std::max(1, std::atoi(pVal));
		else if(std::strcmp(pOpt, "--threads") == 0)
			Cfg.m_Threads = std::max(1, std::atoi(pVal));
		else if(std::strcmp(pOpt, "--seed") == 0)
			Cfg.m_Seed = std::strtoull(pVal, nullptr, 10);
		else if(std::strcmp(pOpt, "--model") == 0)
			Cfg.m_ModelPath = pVal;
		else if(std::strcmp(pOpt, "--eval-vs-model") == 0)
			Cfg.m_BaselineModelPath = pVal;
		else if(std::strcmp(pOpt, "--eval-cand-level") == 0)
			Cfg.m_EvalCandLevel = ParseBotLevelArg(pVal);
		else if(std::strcmp(pOpt, "--eval-base-level") == 0)
			Cfg.m_EvalBaseLevel = ParseBotLevelArg(pVal);
		else if(std::strcmp(pOpt, "--out") == 0)
			Cfg.m_OutPath = pVal;
		else if(std::strcmp(pOpt, "--enable-heads") == 0)
			Cfg.m_EnableHeads = ParseEnableHeads(pVal);
		else if(std::strcmp(pOpt, "--mix-adv-ratio") == 0)
			Cfg.m_MixAdvRatio = std::max(0.0, std::min(1.0, std::atof(pVal)));
		else if(std::strcmp(pOpt, "--adv-worlds") == 0)
			Cfg.m_AdvWorlds = std::max(2, std::atoi(pVal));
		else if(std::strcmp(pOpt, "--explore-prob") == 0)
			Cfg.m_ExploreProb = std::max(0.0, std::min(1.0, std::atof(pVal)));
		else if(std::strcmp(pOpt, "--force-reveal-prob") == 0)
			Cfg.m_ForceRevealProb = std::max(0.0, std::min(1.0, std::atof(pVal)));
		else if(std::strcmp(pOpt, "--wp-bonus") == 0)
			Cfg.m_WpBonus = static_cast<float>(std::atof(pVal));
		else if(std::strcmp(pOpt, "--double-ev-margin") == 0)
			Cfg.m_DoubleEvMargin = static_cast<float>(std::atof(pVal));
		else if(std::strcmp(pOpt, "--double-wp-min") == 0)
			Cfg.m_DoubleWpMin = static_cast<float>(std::atof(pVal));
		else if(std::strcmp(pOpt, "--reveal-ev-margin") == 0)
			Cfg.m_RevealEvMargin = static_cast<float>(std::atof(pVal));
		else if(std::strcmp(pOpt, "--reveal-wp-min") == 0)
			Cfg.m_RevealWpMin = static_cast<float>(std::atof(pVal));
		else if(std::strcmp(pOpt, "--rob-ev-margin") == 0)
			Cfg.m_RobEvMargin = static_cast<float>(std::atof(pVal));
		else
		{
			std::fprintf(stderr, "unknown option: %s\n", pOpt);
			return 2;
		}
	}

	if(Cfg.m_ModelPath.empty() || (!Cfg.m_EvalVsV1 && Cfg.m_BaselineModelPath.empty() && Cfg.m_OutPath.empty()))
	{
		std::fprintf(stderr, "Usage: %s --stage bid|rob|reveal|double --deals N --model FILE --out FILE [options]\n", argv[0]);
		return 2;
	}

	std::string ModelError;
	std::shared_ptr<const CBotNeuralModel> pModel = LoadExpertModelFromFile(Cfg.m_ModelPath.c_str(), &ModelError);
	if(!pModel)
	{
		std::fprintf(stderr, "failed to load model %s: %s\n", Cfg.m_ModelPath.c_str(), ModelError.c_str());
		return 1;
	}
	SetGlobalExpertModel(pModel);
	if(!Cfg.m_BaselineModelPath.empty())
	{
		std::string BaseErr;
		std::shared_ptr<const CBotNeuralModel> pBase = LoadExpertModelFromFile(Cfg.m_BaselineModelPath.c_str(), &BaseErr);
		if(!pBase)
		{
			std::fprintf(stderr, "failed to load baseline model %s: %s\n", Cfg.m_BaselineModelPath.c_str(), BaseErr.c_str());
			return 1;
		}
		return RunEvalVsModel(Cfg, pModel, pBase);
	}
	if(Cfg.m_EvalVsV1)
		return RunEvalVsV1(Cfg, pModel.get());
	std::printf("[p2-datagen] stage=%s deals=%d threads=%d seed=%llu model_v=%d has_phases=%d enable_heads=0x%x mix_adv=%.2f adv_worlds=%d explore=%.2f\n",
		StageName(Cfg.m_Stage), Cfg.m_Deals, Cfg.m_Threads, static_cast<unsigned long long>(Cfg.m_Seed),
		pModel->FormatVersion(), pModel->HasPhaseModels() ? 1 : 0, Cfg.m_EnableHeads,
		Cfg.m_MixAdvRatio, Cfg.m_AdvWorlds, Cfg.m_ExploreProb);
	std::fflush(stdout);

	const auto Start = std::chrono::steady_clock::now();
	std::atomic<int> NextDeal{0};
	std::atomic<int> DoneDeals{0};
	std::vector<std::vector<SSampleRecord>> ThreadSamples(static_cast<size_t>(Cfg.m_Threads));

	std::vector<std::thread> Threads;
	Threads.reserve(static_cast<size_t>(Cfg.m_Threads));
	for(int T = 0; T < Cfg.m_Threads; T++)
	{
		Threads.emplace_back([&, T]() {
			auto &Local = ThreadSamples[static_cast<size_t>(T)];
			Local.reserve(static_cast<size_t>(Cfg.m_Deals / Cfg.m_Threads + 64));
			while(true)
			{
				const int Deal = NextDeal.fetch_add(1);
				if(Deal >= Cfg.m_Deals)
					break;
				SSampleRecord Rec;
				if(ProcessDeal(Deal, Cfg, pModel.get(), Rec))
					Local.push_back(std::move(Rec));
				const int Done = DoneDeals.fetch_add(1) + 1;
				if(Done % 2000 == 0 || Done == Cfg.m_Deals)
				{
					const double Sec = std::chrono::duration<double>(
						std::chrono::steady_clock::now() - Start).count();
					std::printf("[p2-datagen] stage=%s progress=%d/%d (%.1f deals/s, %.1fs)\n",
						StageName(Cfg.m_Stage), Done, Cfg.m_Deals, Done / std::max(0.01, Sec), Sec);
					std::fflush(stdout);
				}
			}
		});
	}
	for(auto &Th : Threads)
		Th.join();

	size_t TotalSamples = 0;
	for(const auto &V : ThreadSamples)
		TotalSamples += V.size();

	const std::filesystem::path OutPath(Cfg.m_OutPath);
	if(!OutPath.parent_path().empty())
		std::filesystem::create_directories(OutPath.parent_path());
	std::ofstream Out(Cfg.m_OutPath, std::ios::binary | std::ios::trunc);
	if(!Out)
	{
		std::fprintf(stderr, "cannot open output file %s\n", Cfg.m_OutPath.c_str());
		return 1;
	}
	const char Magic[8] = {'D', 'D', 'Z', 'P', '2', 'D', '0', '1'};
	const uint32_t StageU32 = static_cast<uint32_t>(Cfg.m_Stage);
	const uint32_t FeatDimU32 = static_cast<uint32_t>(StageFeatDim(Cfg.m_Stage));
	const uint32_t NumActionsU32 = static_cast<uint32_t>(StageNumActions(Cfg.m_Stage));
	const uint32_t NumSamplesU32 = static_cast<uint32_t>(TotalSamples);
	Out.write(Magic, 8);
	Out.write(reinterpret_cast<const char *>(&StageU32), 4);
	Out.write(reinterpret_cast<const char *>(&FeatDimU32), 4);
	Out.write(reinterpret_cast<const char *>(&NumActionsU32), 4);
	Out.write(reinterpret_cast<const char *>(&NumSamplesU32), 4);
	for(const auto &V : ThreadSamples)
	{
		for(const auto &Rec : V)
		{
			Out.write(reinterpret_cast<const char *>(Rec.m_Data.data()),
				static_cast<std::streamsize>(Rec.m_Data.size() * sizeof(float)));
		}
	}
	Out.close();

	const double Wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - Start).count();
	std::printf("[p2-datagen] done stage=%s samples=%zu/%d wall=%.2fs out=%s\n",
		StageName(Cfg.m_Stage), TotalSamples, Cfg.m_Deals, Wall, Cfg.m_OutPath.c_str());
	return 0;
}
