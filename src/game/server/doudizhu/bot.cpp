#include "bot.h"
#include "bot_expert.h"
#include "bot_nn.h"

#include "cards.h"
#include "rules.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>

namespace doudizhu
{
namespace
{
constexpr int SEQUENCE_TOP_RANK = RANK_ACE;
constexpr int MIN_STRAIGHT = 5;
constexpr int MIN_PAIR_STRAIGHT = 3;
constexpr int MIN_AIRPLANE = 2;

uint64_t MixPhaseSeed(uint64_t Seed, uint64_t Salt)
{
	uint64_t Z = Seed + Salt * 0xD1342543DE82EF95ULL;
	Z = (Z ^ (Z >> 33)) * 0xFF51AFD7ED558CCDULL;
	Z = (Z ^ (Z >> 33)) * 0xC4CEB9FE1A85EC53ULL;
	return Z ^ (Z >> 33);
}

// Deterministic triangular noise in [-Amp, +Amp] for BASIC (thinking level 0) phase jitter.
double BasicTriangularJitter(uint64_t Seed, uint64_t Salt, double Amp)
{
	const uint64_t A = MixPhaseSeed(Seed, Salt * 2 + 1);
	const uint64_t B = MixPhaseSeed(Seed, Salt * 2 + 2);
	const double U1 = static_cast<double>(A >> 11) * (1.0 / 9007199254740992.0);
	const double U2 = static_cast<double>(B >> 11) * (1.0 / 9007199254740992.0);
	return (U1 - U2) * Amp;
}

uint64_t HashObservationForDouble(const CBotObservation &Observation)
{
	uint64_t H = 1469598103934665603ULL;
	auto Mix = [&H](uint64_t V) {
		H ^= V;
		H *= 1099511628211ULL;
	};
	Mix(static_cast<uint64_t>(Observation.m_Seat + 1));
	Mix(static_cast<uint64_t>(Observation.m_LandlordSeat + 3));
	Mix(static_cast<uint64_t>(Observation.m_HighestBid + 7));
	Mix(static_cast<uint64_t>(Observation.m_aHistory.size()));
	for(const CCard &Card : Observation.m_Hand)
		Mix(static_cast<uint64_t>(Card.m_Rank * 8 + Card.m_Suit + 1));
	return H;
}

CAction MakeAction(int Seat, EActionType Type, int Value = 0, const CCardList &Cards = CCardList())
{
	CAction Action;
	Action.m_Seat = Seat;
	Action.m_Type = Type;
	Action.m_Value = Value;
	Action.m_Cards = Cards;
	return Action;
}

void CountCards(const CCardList &Cards, int *pCounts)
{
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		pCounts[Rank] = 0;
	for(const CCard &Card : Cards)
	{
		if(Card.m_Rank < RANK_COUNT)
			pCounts[Card.m_Rank]++;
	}
}

int EstimateFromCounts(const int *pSource)
{
	int Counts[RANK_COUNT];
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		Counts[Rank] = pSource[Rank];
	int Plays = 0;

	if(Counts[RANK_BLACK_JOKER] > 0 && Counts[RANK_RED_JOKER] > 0)
	{
		Plays++;
		Counts[RANK_BLACK_JOKER] = 0;
		Counts[RANK_RED_JOKER] = 0;
	}
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		if(Counts[Rank] == 4)
		{
			Plays++;
			Counts[Rank] = 0;
		}
	}
	for(int Start = 0; Start <= SEQUENCE_TOP_RANK;)
	{
		if(Counts[Start] < 3)
		{
			Start++;
			continue;
		}
		int End = Start;
		while(End + 1 <= SEQUENCE_TOP_RANK && Counts[End + 1] >= 3)
			End++;
		if(End - Start + 1 >= MIN_AIRPLANE)
		{
			Plays++;
			for(int Rank = Start; Rank <= End; Rank++)
				Counts[Rank] -= 3;
		}
		Start = End + 1;
	}
	for(int Start = 0; Start <= SEQUENCE_TOP_RANK;)
	{
		if(Counts[Start] < 2)
		{
			Start++;
			continue;
		}
		int End = Start;
		while(End + 1 <= SEQUENCE_TOP_RANK && Counts[End + 1] >= 2)
			End++;
		if(End - Start + 1 >= MIN_PAIR_STRAIGHT)
		{
			Plays++;
			for(int Rank = Start; Rank <= End; Rank++)
				Counts[Rank] -= 2;
		}
		Start = End + 1;
	}
	for(int Start = 0; Start <= SEQUENCE_TOP_RANK;)
	{
		if(Counts[Start] < 1)
		{
			Start++;
			continue;
		}
		int End = Start;
		while(End + 1 <= SEQUENCE_TOP_RANK && Counts[End + 1] >= 1)
			End++;
		if(End - Start + 1 >= MIN_STRAIGHT)
		{
			Plays++;
			for(int Rank = Start; Rank <= End; Rank++)
				Counts[Rank] -= 1;
		}
		Start = End + 1;
	}

	int Trios = 0;
	int Pairs = 0;
	int Singles = 0;
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		if(Counts[Rank] >= 3)
			Trios++;
		else if(Counts[Rank] == 2)
			Pairs++;
		else if(Counts[Rank] == 1)
			Singles++;
	}
	const int PairsAbsorbed = std::min(Trios, Pairs);
	Pairs -= PairsAbsorbed;
	const int SinglesAbsorbed = std::min(Trios - PairsAbsorbed, Singles);
	Singles -= SinglesAbsorbed;
	Plays += Trios + Pairs + Singles;
	return std::max(Plays, 0);
}

// Neural non-play phase decision shared across all three thinking tiers.
// BASIC adds deterministic mild EV jitter and relaxed thresholds; ADVANCED and
// EXPERT use calibrated deterministic AlphaDou EV + WP guardrails.
// When the model or phase heads are unavailable, returns a minimal legal safe
// action with m_FellBack = true (no heuristic fallback).
CBotDecision ChooseNeuralPhaseAction(const CBotObservation &Observation, EBotLevel Level, uint64_t Seed)
{
	CBotDecision Decision;
	Decision.m_Level = Level;

	auto MakeSafeFallback = [&](EActionType Type, int Value, EBotFallbackReason Reason) {
		Decision.m_Action = MakeAction(Observation.m_Seat, Type, Value);
		Decision.m_FellBack = true;
		Decision.m_FallbackReason = Reason;
		return Decision;
	};

	const std::shared_ptr<const CBotNeuralModel> pModel = GetGlobalExpertModel();
	if(!pModel || !pModel->HasPhaseModels())
	{
		if(Observation.m_State == ESessionState::BIDDING)
			return MakeSafeFallback(EActionType::BID, Observation.m_HighestBid == 0 ? 1 : 0, EBotFallbackReason::NO_MODEL);
		if(Observation.m_State == ESessionState::ROBBING)
			return MakeSafeFallback(EActionType::DECLINE_ROB, 0, EBotFallbackReason::NO_MODEL);
		return MakeSafeFallback(EActionType::PASS, 0, EBotFallbackReason::NO_MODEL);
	}

	const double WpBonus = Level == EBotLevel::EXPERT ? 0.8 : (Level == EBotLevel::ADVANCED ? 0.6 : 0.3);
	const double JitterAmp = Level == EBotLevel::BASIC ? 0.70 : (Level == EBotLevel::ADVANCED ? 0.25 : 0.0);
	const double RobEvMargin = Level == EBotLevel::EXPERT ? 0.30 : (Level == EBotLevel::ADVANCED ? 0.22 : 0.05);
	const double RevealEvMargin = Level == EBotLevel::EXPERT ? 0.80 : (Level == EBotLevel::ADVANCED ? 0.65 : 0.45);
	const float RevealWpMin = Level == EBotLevel::EXPERT ? 0.65f : (Level == EBotLevel::ADVANCED ? 0.62f : 0.58f);

	if(Observation.m_State == ESessionState::BIDDING)
	{
		float aEv[4] = {};
		float aWp[4] = {};
		if(!pModel->EvaluateBid(Observation, aEv, aWp))
			return MakeSafeFallback(EActionType::BID, 0, EBotFallbackReason::NO_ACTION);
		int Best = 0;
		double BestScore = -1e18;
		int Candidates = 0;
		for(int Action = 0; Action <= 3; Action++)
		{
			if(Action > 0 && Action <= Observation.m_HighestBid)
				continue;
			if(!std::isfinite(aEv[Action]) || !std::isfinite(aWp[Action]))
				return MakeSafeFallback(EActionType::BID, 0, EBotFallbackReason::NO_ACTION);
			double Score = static_cast<double>(aEv[Action]) +
				WpBonus * (static_cast<double>(aWp[Action]) - 0.5);
			if(JitterAmp > 0.0)
				Score += BasicTriangularJitter(Seed, static_cast<uint64_t>(Action) + 11, JitterAmp);
			if(Candidates == 0 || Score > BestScore)
			{
				Best = Action;
				BestScore = Score;
				Candidates++;
			}
			else
			{
				Candidates++;
			}
		}
		Decision.m_Action = MakeAction(Observation.m_Seat, EActionType::BID, Best);
		Decision.m_Candidates = Candidates;
		Decision.m_Value = BestScore;
		return Decision;
	}

	if(Observation.m_State == ESessionState::ROBBING)
	{
		if(!Observation.m_RobEnabled || Observation.m_Seat == Observation.m_LandlordCandidate)
		{
			Decision.m_Action = MakeAction(Observation.m_Seat, EActionType::DECLINE_ROB);
			Decision.m_Candidates = 1;
			return Decision;
		}
		float aEv[2] = {};
		float aWp[2] = {};
		if(!pModel->EvaluateRob(Observation, aEv, aWp) ||
			!std::isfinite(aEv[0]) || !std::isfinite(aEv[1]) ||
			!std::isfinite(aWp[0]) || !std::isfinite(aWp[1]))
			return MakeSafeFallback(EActionType::DECLINE_ROB, 0, EBotFallbackReason::NO_ACTION);
		const double Jitter = JitterAmp > 0.0 ? BasicTriangularJitter(Seed, 31, JitterAmp) : 0.0;
		const double DeclineScore = static_cast<double>(aEv[0]) + WpBonus * (static_cast<double>(aWp[0]) - 0.5);
		const double RobScore = static_cast<double>(aEv[1]) + WpBonus * (static_cast<double>(aWp[1]) - 0.5) + Jitter;
		const bool DoRob = (RobScore > DeclineScore + RobEvMargin) &&
			(static_cast<double>(aEv[1]) + Jitter > static_cast<double>(aEv[0]) + RobEvMargin);
		Decision.m_Action = MakeAction(Observation.m_Seat, DoRob ? EActionType::ROB : EActionType::DECLINE_ROB);
		Decision.m_Candidates = 2;
		Decision.m_Value = DoRob ? RobScore : DeclineScore;
		return Decision;
	}

	if(Observation.m_State == ESessionState::REVEAL)
	{
		if(!Observation.m_CanReveal || Observation.m_Seat != Observation.m_LandlordSeat)
		{
			Decision.m_Action = MakeAction(Observation.m_Seat, EActionType::PASS);
			Decision.m_Candidates = 1;
			return Decision;
		}
		float aEv[2] = {};
		float aWp[2] = {};
		if(!pModel->EvaluateReveal(Observation, aEv, aWp) ||
			!std::isfinite(aEv[0]) || !std::isfinite(aEv[1]) ||
			!std::isfinite(aWp[0]) || !std::isfinite(aWp[1]))
			return MakeSafeFallback(EActionType::PASS, 0, EBotFallbackReason::NO_ACTION);
		const double Jitter = JitterAmp > 0.0 ? BasicTriangularJitter(Seed, 47, JitterAmp) : 0.0;
		const double DeclineScore = static_cast<double>(aEv[0]) + WpBonus * (static_cast<double>(aWp[0]) - 0.5);
		const double RevealScore = static_cast<double>(aEv[1]) + WpBonus * (static_cast<double>(aWp[1]) - 0.5) + Jitter;
		const bool DoReveal = (RevealScore > DeclineScore + RevealEvMargin) &&
			(static_cast<double>(aEv[1]) + Jitter > static_cast<double>(aEv[0]) + RevealEvMargin) &&
			(aWp[1] >= RevealWpMin);
		Decision.m_Action = MakeAction(Observation.m_Seat, DoReveal ? EActionType::REVEAL : EActionType::PASS);
		Decision.m_Candidates = 2;
		Decision.m_Value = DoReveal ? RevealScore : DeclineScore;
		return Decision;
	}

	Decision.m_Action = MakeAction(Observation.m_Seat, EActionType::PASS);
	return Decision;
}

} // namespace

const char *BotLevelName(EBotLevel Level)
{
	switch(Level)
	{
	case EBotLevel::BASIC: return "basic";
	case EBotLevel::ADVANCED: return "advanced";
	case EBotLevel::EXPERT: return "expert";
	default: return "unknown";
	}
}

const char *BotFallbackReasonName(EBotFallbackReason Reason)
{
	switch(Reason)
	{
	case EBotFallbackReason::NONE: return "none";
	case EBotFallbackReason::INVALID_OBSERVATION: return "invalid_observation";
	case EBotFallbackReason::INVALID_SETTINGS: return "invalid_settings";
	case EBotFallbackReason::NO_CANDIDATES: return "no_candidates";
	case EBotFallbackReason::UNSEEN_POOL_FAILED: return "unseen_pool_failed";
	case EBotFallbackReason::NO_WORLDS: return "no_worlds";
	case EBotFallbackReason::NO_ACTION: return "no_action";
	case EBotFallbackReason::NO_MODEL: return "no_model";
	default: return "unknown";
	}
}

EBotLevel BotLevelFromInt(int Value, EBotLevel Default)
{
	if(Value == static_cast<int>(EBotLevel::BASIC))
		return EBotLevel::BASIC;
	if(Value == static_cast<int>(EBotLevel::ADVANCED))
		return EBotLevel::ADVANCED;
	if(Value == static_cast<int>(EBotLevel::EXPERT))
		return EBotLevel::EXPERT;
	return Default;
}

int EstimateRemainingPlays(const CCardList &Hand)
{
	int Counts[RANK_COUNT];
	CountCards(Hand, Counts);
	return EstimateFromCounts(Counts);
}

int HandStrength(const CCardList &Hand)
{
	if(Hand.empty())
		return 0;
	const int Plays = EstimateRemainingPlays(Hand);
	const int Twos = CountRank(Hand, RANK_TWO);
	const int Jokers = CountRank(Hand, RANK_BLACK_JOKER) + CountRank(Hand, RANK_RED_JOKER);
	int Bombs = 0;
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		if(CountRank(Hand, Rank) == 4)
			Bombs++;
	}
	const int Shape = 4 * (10 - Plays);
	const int Control = 3 * Twos + 5 * Jokers;
	return Shape + Control + 8 * Bombs;
}

bool BotWantsToDouble(const CBotObservation &Observation, EBotLevel Level)
{
	if(!Observation.m_CanDouble || !Observation.m_FarmerDoubleEnabled)
		return false;
	if(Observation.m_Seat < 0 || Observation.m_Seat >= Observation.m_SeatCount ||
		Observation.m_Seat == Observation.m_LandlordSeat)
		return false;
	const std::shared_ptr<const CBotNeuralModel> pModel = GetGlobalExpertModel();
	if(!pModel || !pModel->HasPhaseModels())
		return false;
	float aEv[2] = {};
	float aWp[2] = {};
	if(!pModel->EvaluateDouble(Observation, aEv, aWp) ||
		!std::isfinite(aEv[0]) || !std::isfinite(aEv[1]) || !std::isfinite(aWp[1]))
		return false;

	if(Level == EBotLevel::BASIC)
	{
		const double Jitter = BasicTriangularJitter(HashObservationForDouble(Observation), 61, 0.55);
		return (static_cast<double>(aEv[1]) + Jitter > static_cast<double>(aEv[0]) + 0.15) && (aWp[1] >= 0.52f);
	}
	if(Level == EBotLevel::ADVANCED)
		return (aEv[1] > aEv[0] + 0.45f) && (aWp[1] >= 0.57f);
	return (aEv[1] > aEv[0] + 0.50f) && (aWp[1] >= 0.58f);
}

CBotDecision ChooseBotAction(const CBotObservation &Observation, EBotLevel Level,
	const CBotSearchSettings &Settings, uint64_t Seed)
{
	if(Observation.m_Seat < 0 || Observation.m_Seat >= Observation.m_SeatCount)
	{
		CBotDecision Decision;
		Decision.m_Level = Level;
		Decision.m_FellBack = true;
		Decision.m_FallbackReason = EBotFallbackReason::INVALID_OBSERVATION;
		return Decision;
	}
	if(Observation.m_State == ESessionState::PLAYING)
		return ChooseNeuralPlayAction(Observation, Level, Settings, Seed);
	return ChooseNeuralPhaseAction(Observation, Level, Seed);
}

} // namespace doudizhu
