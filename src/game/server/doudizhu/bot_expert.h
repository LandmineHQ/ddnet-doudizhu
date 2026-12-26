#ifndef GAME_SERVER_DOUDIZHU_BOT_EXPERT_H
#define GAME_SERVER_DOUDIZHU_BOT_EXPERT_H

#include "bot.h"

#include <array>
#include <cstdint>
#include <vector>

namespace doudizhu
{
// Neural play-phase policy shared across all three thinking tiers (BASIC = 0,
// ADVANCED = 1, EXPERT = 2). Uses only CBotObservation public facts, the loaded
// neural network (`data/doudizhu_ai.bin`), belief-guided multi-world lookahead
// (EXPERT), and exact Alpha-Beta endgame solving (ADVANCED / EXPERT).
CBotDecision ChooseNeuralPlayAction(const CBotObservation &Observation, EBotLevel Level,
	const CBotSearchSettings &Settings, uint64_t Seed);

// Convenience wrapper calling ChooseNeuralPlayAction with EBotLevel::EXPERT.
CBotDecision ChooseExpertAction(const CBotObservation &Observation,
	const CBotSearchSettings &Settings, uint64_t Seed);

// Test-only exact solver / sampler access. Production decisions never call
// these; the query carries a complete small world explicitly so unit tests can
// compare the exact minimax against an independent reference implementation.
namespace expert_test
{
struct SExactQuery
{
	int m_SeatCount = 3;
	int m_LandlordSeat = 0;
	int m_ActingSeat = 0;
	int m_aCounts[MAX_SEATS][RANK_COUNT] = {};
	bool m_RoundOpen = true;
	CPlay m_LastPlay;
	int m_LastPlaySeat = -1;
	int m_ConsecutivePasses = 0;
	// Optional multiplier / spring context for score-maximizing exact queries.
	int m_BaseMult = 1;
	int m_MaxMultiplier = 64;
	int m_BombCount = 0;
	int m_LandlordPlays = 2;
	int m_FarmerPlays = 1;
};

struct SRootValue
{
	bool m_Pass = false;
	ECombination m_Combination = COMBO_INVALID;
	int m_MainRank = -1;
	int m_SequenceLength = 0;
	int m_WingSize = 0;
	int m_Cards = 0;
	std::array<uint8_t, RANK_COUNT> m_aRemove{};
	// +1 when the acting seat's camp wins, -1 when it loses, -2 when the node
	// budget prevented an exact result.
	int m_Value = -2;
	// Exact signed multiplier score from the acting seat's camp perspective
	// (e.g. +2 for 2x rocket win, -1 for 1x loss), or INT_MIN when unsolved.
	int m_Score = -2147483647 - 1;
};

struct SExactResult
{
	// Landlord-perspective and acting-seat-perspective values. For a complete
	// zero-sum solution this equals the best root value for the acting side.
	int m_LandlordValue = -2;
	int m_ActorValue = -2;
	// Exact signed multiplier scores (positive = camp win, negative = camp loss),
	// or INT_MIN when unsolved.
	int m_LandlordScore = -2147483647 - 1;
	int m_ActorScore = -2147483647 - 1;
	std::vector<SRootValue> m_aRoots;
};

SExactResult SolveExact(const SExactQuery &Query, int NodeLimit = 500000);

struct SWorldSample
{
	int m_aCounts[MAX_SEATS][RANK_COUNT] = {};
	double m_Weight = 0.0;
};

// Returns the sampled worlds used by the expert for an observation. Exposed
// only so tests can assert public-card conservation and bottom-card ownership.
std::vector<SWorldSample> SampleWorlds(const CBotObservation &Observation,
	const CBotSearchSettings &Settings, uint64_t Seed);
} // namespace expert_test
} // namespace doudizhu

#endif
