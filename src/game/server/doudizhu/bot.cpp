#include "bot.h"
#include "bot_expert.h"
#include "bot_nn.h"

#include "cards.h"
#include "rules.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

namespace doudizhu
{
namespace
{
// Sequences never contain a two or a joker.
constexpr int SEQUENCE_TOP_RANK = RANK_ACE;
// Shortest legal sequences. A straight is five ranks, a pair straight three
// pairs, an airplane two trios.
constexpr int MIN_STRAIGHT = 5;
constexpr int MIN_PAIR_STRAIGHT = 3;
constexpr int MIN_AIRPLANE = 2;

// Bidding and doubling thresholds, on the HandStrength scale. They are the only
// place that scale is interpreted.
constexpr int STRENGTH_BID_ONE = 16;
constexpr int STRENGTH_BID_TWO = 22;
constexpr int STRENGTH_BID_THREE = 28;
constexpr int STRENGTH_ROB = 26;
constexpr int STRENGTH_REVEAL = 30;
constexpr int STRENGTH_DOUBLE = 24;

// splitmix64. A local stream keeps the search independent of the session random
// source: the same observation and seed must produce the same decision, and a
// bot must never consume randomness the deal depends on.
class CPrng
{
public:
	explicit CPrng(uint64_t Seed) : m_State(Seed) {}

	uint64_t Next()
	{
		uint64_t Z = (m_State += 0x9E3779B97F4A7C15ULL);
		Z = (Z ^ (Z >> 30)) * 0xBF58476D1CE4E5B9ULL;
		Z = (Z ^ (Z >> 27)) * 0x94D049BB133111EBULL;
		return Z ^ (Z >> 31);
	}

	uint32_t Bits32() { return static_cast<uint32_t>(Next() >> 32); }

	int Below(int Bound)
	{
		if(Bound <= 1)
			return 0;
		return static_cast<int>(Bits32() % static_cast<uint32_t>(Bound));
	}

	// Uniform in [0, 1).
	double Unit() { return static_cast<double>(Next() >> 11) * (1.0 / 9007199254740992.0); }

private:
	uint64_t m_State;
};

uint64_t MixSeed(uint64_t Seed, uint64_t Salt)
{
	uint64_t Z = Seed + Salt * 0xD1342543DE82EF95ULL;
	Z = (Z ^ (Z >> 33)) * 0xFF51AFD7ED558CCDULL;
	Z = (Z ^ (Z >> 33)) * 0xC4CEB9FE1A85EC53ULL;
	return Z ^ (Z >> 33);
}

template<typename T>
void ShuffleAny(std::vector<T> &Items, CPrng &Rng)
{
	for(size_t Index = Items.size(); Index > 1; --Index)
	{
		const size_t Other = static_cast<size_t>(Rng.Below(static_cast<int>(Index)));
		std::swap(Items[Index - 1], Items[Other]);
	}
}

CCardList RemoveCards(const CCardList &Hand, const CCardList &Cards)
{
	CCardList Rest = Hand;
	for(const CCard &Card : Cards)
	{
		auto It = std::find(Rest.begin(), Rest.end(), Card);
		if(It != Rest.end())
			Rest.erase(It);
	}
	return Rest;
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

int CountTotal(const int *pCounts)
{
	int Total = 0;
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		Total += pCounts[Rank];
	return Total;
}

// Number of plays the rest of the hand still needs under a greedy split. The
// order is rockets, bombs, airplane cores, pair straights, straights, and then
// trios, pairs and singles, where each trio may absorb one wing. It is an
// estimate of hand shape, not the exact minimum number of plays.
int EstimateFromCounts(const int *pSource)
{
	int Counts[RANK_COUNT];
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		Counts[Rank] = pSource[Rank];
	int Plays = 0;

	// The rocket is one play and is never worth splitting.
	if(Counts[RANK_BLACK_JOKER] > 0 && Counts[RANK_RED_JOKER] > 0)
	{
		Plays++;
		Counts[RANK_BLACK_JOKER] = 0;
		Counts[RANK_RED_JOKER] = 0;
	}
	// Bombs stay whole: a bomb is usually worth more than the cards it would
	// contribute to a straight, and the estimate only has to be monotone.
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		if(Counts[Rank] == 4)
		{
			Plays++;
			Counts[Rank] = 0;
		}
	}

	// Airplane cores: a maximal run of at least two consecutive trios.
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

	// Pair straights: three or more consecutive pairs.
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

	// Straights: five or more consecutive ranks.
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

	// Each trio can carry one wing, either a pair or a single, which saves the
	// play that wing would otherwise need on its own.
	const int PairsAbsorbed = std::min(Trios, Pairs);
	Pairs -= PairsAbsorbed;
	const int SinglesAbsorbed = std::min(Trios - PairsAbsorbed, Singles);
	Singles -= SinglesAbsorbed;
	Plays += Trios + Pairs + Singles;
	return std::max(Plays, 0);
}

// Shape of a play without its card identities. Playouts only need rank counts,
// so a shape and a per rank removal table replace the card list the real rules
// carry. A shape is validated by the rule engine before it becomes a real move;
// inside the search it only has to compare consistently.
struct CPlayShape
{
	ECombination m_Combination = COMBO_INVALID;
	int m_MainRank = -1;
	int m_SequenceLength = 0;
	int m_WingSize = 0;
	int m_Cards = 0;

	bool IsValid() const { return m_Combination != COMBO_INVALID; }
};

CPlayShape ShapeOf(const CPlay &Play)
{
	CPlayShape Shape;
	Shape.m_Combination = Play.m_Combination;
	Shape.m_MainRank = Play.m_MainRank;
	Shape.m_SequenceLength = Play.m_SequenceLength;
	Shape.m_WingSize = Play.m_WingSize;
	Shape.m_Cards = static_cast<int>(Play.m_Cards.size());
	return Shape;
}

void SetPlay(CPlayShape &Shape, ECombination Combination, int MainRank, int SequenceLength, int WingSize, int Cards)
{
	Shape.m_Combination = Combination;
	Shape.m_MainRank = MainRank;
	Shape.m_SequenceLength = SequenceLength;
	Shape.m_WingSize = WingSize;
	Shape.m_Cards = Cards;
}

// Chooses wing ranks for a core group. Wings may come from any rank that has
// cards left after the core is taken, including a rank that also contributes to
// an airplane core: the rule engine allows an airplane with single wings to use
// a fourth card of a core rank as a wing, and forbids only a pair wing on a core
// rank, which is handled by the per wing group size.
bool PickWings(const int *pRemaining, const bool *pBlocked, int WingCount, int Needed, int *pOut)
{
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		pOut[Rank] = -1;
	int Picked = 0;
	while(Picked < Needed)
	{
		int Best = -1;
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		{
			if(pBlocked[Rank] || pRemaining[Rank] < WingCount)
				continue;
			bool Used = false;
			for(int Index = 0; Index < Picked; Index++)
			{
				if(pOut[Index] == Rank)
					Used = true;
			}
			if(Used)
				continue;
			if(Best < 0 || pRemaining[Rank] < pRemaining[Best])
				Best = Rank;
		}
		if(Best < 0)
			return false;
		pOut[Picked++] = Best;
	}
	return true;
}

void ClearRemove(int *pRemove)
{
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		pRemove[Rank] = 0;
}

// Fills the removal table of a core play plus wings.
// Fills the removal table of a core play plus wings. A wing on a core rank adds
// to the core count, which is how an airplane uses the fourth card of a trio
// rank as a single wing.
void BuildRemove(int *pRemove, int CoreStart, int CoreEnd, int CoreCount, const int *pWings, int WingCount, int WingRanks)
{
	ClearRemove(pRemove);
	for(int Rank = CoreStart; Rank <= CoreEnd; Rank++)
		pRemove[Rank] = CoreCount;
	for(int Index = 0; Index < WingRanks; Index++)
	{
		if(pWings[Index] >= 0)
			pRemove[pWings[Index]] += WingCount;
	}
}

int WingNeeded(ECombination Combination, int Length)
{
	switch(Combination)
	{
	case COMBO_TRIO_SINGLE: return 1;
	case COMBO_TRIO_PAIR: return 1;
	case COMBO_AIRPLANE_SINGLE: return Length;
	case COMBO_AIRPLANE_PAIR: return Length;
	case COMBO_FOUR_TWO_SINGLES: return 2;
	case COMBO_FOUR_TWO_PAIRS: return 2;
	default: return 0;
	}
}

int WingSizeOf(ECombination Combination)
{
	switch(Combination)
	{
	case COMBO_TRIO_SINGLE: return 1;
	case COMBO_TRIO_PAIR: return 2;
	case COMBO_AIRPLANE_SINGLE: return 1;
	case COMBO_AIRPLANE_PAIR: return 2;
	case COMBO_FOUR_TWO_SINGLES: return 1;
	case COMBO_FOUR_TWO_PAIRS: return 2;
	default: return 0;
	}
}

// True when the counts can form the requested core run.
bool HasRun(const int *pCounts, int Start, int Length, int PerRank)
{
	if(Start < 0 || Start + Length - 1 > SEQUENCE_TOP_RANK)
		return false;
	for(int Rank = Start; Rank < Start + Length; Rank++)
	{
		if(pCounts[Rank] < PerRank)
			return false;
	}
	return true;
}

// Builds one play of the given combination at the given main rank, with wings,
// when the counts allow it. Returns false and leaves the shape untouched
// otherwise.
bool BuildCombination(const int *pCounts, ECombination Combination, int MainRank, int Length,
	CPlayShape &Shape, int *pRemove)
{
	switch(Combination)
	{
	case COMBO_SINGLE:
	case COMBO_PAIR:
	case COMBO_TRIO:
	{
		const int PerRank = Combination == COMBO_SINGLE ? 1 : (Combination == COMBO_PAIR ? 2 : 3);
		if(pCounts[MainRank] < PerRank)
			return false;
		BuildRemove(pRemove, MainRank, MainRank, PerRank, nullptr, 0, 0);
		SetPlay(Shape, Combination, MainRank, 0, 0, PerRank);
		return true;
	}
	case COMBO_BOMB:
	{
		if(pCounts[MainRank] != 4)
			return false;
		BuildRemove(pRemove, MainRank, MainRank, 4, nullptr, 0, 0);
		SetPlay(Shape, COMBO_BOMB, MainRank, 0, 0, 4);
		return true;
	}
	case COMBO_ROCKET:
	{
		if(pCounts[RANK_BLACK_JOKER] < 1 || pCounts[RANK_RED_JOKER] < 1)
			return false;
		ClearRemove(pRemove);
		pRemove[RANK_BLACK_JOKER] = 1;
		pRemove[RANK_RED_JOKER] = 1;
		SetPlay(Shape, COMBO_ROCKET, RANK_RED_JOKER, 0, 0, 2);
		return true;
	}
	case COMBO_STRAIGHT:
	{
		if(Length < MIN_STRAIGHT)
			return false;
		const int Start = MainRank - Length + 1;
		if(!HasRun(pCounts, Start, Length, 1))
			return false;
		BuildRemove(pRemove, Start, MainRank, 1, nullptr, 0, 0);
		SetPlay(Shape, COMBO_STRAIGHT, MainRank, Length, 0, Length);
		return true;
	}
	case COMBO_PAIR_STRAIGHT:
	{
		if(Length < MIN_PAIR_STRAIGHT)
			return false;
		const int Start = MainRank - Length + 1;
		if(!HasRun(pCounts, Start, Length, 2))
			return false;
		BuildRemove(pRemove, Start, MainRank, 2, nullptr, 0, 0);
		SetPlay(Shape, COMBO_PAIR_STRAIGHT, MainRank, Length, 2, Length * 2);
		return true;
	}
	default:
		break;
	}

	// Every remaining combination has a core group plus wings.
	int CoreStart = MainRank;
	int CoreEnd = MainRank;
	int CoreCount = 3;
	int CoreLength = 1;
	if(Combination == COMBO_AIRPLANE || Combination == COMBO_AIRPLANE_SINGLE || Combination == COMBO_AIRPLANE_PAIR)
	{
		if(Length < MIN_AIRPLANE)
			return false;
		CoreStart = MainRank - Length + 1;
		CoreEnd = MainRank;
		CoreCount = 3;
		CoreLength = Length;
		if(!HasRun(pCounts, CoreStart, CoreLength, 3))
			return false;
	}
	else if(Combination == COMBO_FOUR_TWO_SINGLES || Combination == COMBO_FOUR_TWO_PAIRS)
	{
		if(pCounts[MainRank] != 4)
			return false;
		CoreCount = 4;
	}
	else if(pCounts[MainRank] < 3)
	{
		return false;
	}

	const int WingSize = WingSizeOf(Combination);
	const int Needed = WingNeeded(Combination, CoreLength);

	// Wings are taken from what is left after the core. A rank inside the core
	// keeps only its excess cards (a trio rank in an airplane can contribute its
	// fourth card as a single wing), which is exactly what WingsMatch allows: a
	// single wing must be one card of a rank, a pair wing exactly two.
	int aRemaining[RANK_COUNT];
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		aRemaining[Rank] = pCounts[Rank];
	for(int Rank = CoreStart; Rank <= CoreEnd; Rank++)
		aRemaining[Rank] -= CoreCount;

	bool aBlocked[RANK_COUNT] = {};
	// A pair wing may never come from a rank that is part of the core, because
	// that rank holds a trio that the play needs whole. A single wing may, which
	// is the excess card handled by aRemaining above.
	if(WingSize == 2)
	{
		for(int Rank = CoreStart; Rank <= CoreEnd; Rank++)
			aBlocked[Rank] = true;
	}

	int aWings[RANK_COUNT];
	if(Needed > 0 && !PickWings(aRemaining, aBlocked, WingSize, Needed, aWings))
		return false;

	BuildRemove(pRemove, CoreStart, CoreEnd, CoreCount, aWings, WingSize, Needed);
	SetPlay(Shape, Combination, MainRank, CoreLength == 1 ? 0 : CoreLength, WingSize,
		CoreCount * CoreLength + Needed * WingSize);
	return true;
}

// Smallest play that beats Previous, or a bomb or rocket upgrade. Responses are
// generated in ascending rank order, so the first hit is the cheapest.
bool FindResponse(const int *pCounts, const CPlayShape &Previous, CPlayShape &Shape, int *pRemove)
{
	if(!Previous.IsValid())
		return false;

	const ECombination Combination = Previous.m_Combination;
	if(Combination == COMBO_ROCKET)
		return false;

	if(Combination == COMBO_BOMB)
	{
		for(int Rank = Previous.m_MainRank + 1; Rank < RANK_COUNT; Rank++)
		{
			if(BuildCombination(pCounts, COMBO_BOMB, Rank, 0, Shape, pRemove))
				return true;
		}
		return BuildCombination(pCounts, COMBO_ROCKET, RANK_RED_JOKER, 0, Shape, pRemove);
	}

	const int Length = Previous.m_SequenceLength;
	for(int Rank = Previous.m_MainRank + 1; Rank < RANK_COUNT; Rank++)
	{
		if(BuildCombination(pCounts, Combination, Rank, Length, Shape, pRemove))
			return true;
	}

	// Nothing of the same shape: a bomb, then the rocket.
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		if(BuildCombination(pCounts, COMBO_BOMB, Rank, 0, Shape, pRemove))
			return true;
	}
	return BuildCombination(pCounts, COMBO_ROCKET, RANK_RED_JOKER, 0, Shape, pRemove);
}

// True when the counts hold an ordinary (non bomb) response to Previous. Used to
// test whether a recorded pass was possible.
bool HasOrdinaryResponse(const int *pCounts, const CPlayShape &Previous)
{
	if(!Previous.IsValid())
		return false;
	if(Previous.m_Combination == COMBO_ROCKET || Previous.m_Combination == COMBO_BOMB)
		return false;
	const int Length = Previous.m_SequenceLength;
	CPlayShape Shape;
	int aRemove[RANK_COUNT];
	for(int Rank = Previous.m_MainRank + 1; Rank < RANK_COUNT; Rank++)
	{
		if(BuildCombination(pCounts, Previous.m_Combination, Rank, Length, Shape, aRemove))
			return true;
	}
	return false;
}

// Leading play of a heuristic rollout: the option that sheds the most cards,
// preferring a lower main rank on a tie, and holding bombs back unless nothing
// else can be led.
bool FindLead(const int *pCounts, CPlayShape &Shape, int *pRemove)
{
	const int Total = CountTotal(pCounts);
	if(Total == 0)
		return false;

	// The whole hand in one play ends the game, so it is always taken.
	if(Total == 4)
	{
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		{
			if(BuildCombination(pCounts, COMBO_BOMB, Rank, 0, Shape, pRemove))
				return true;
		}
	}
	if(Total == 2 && BuildCombination(pCounts, COMBO_ROCKET, RANK_RED_JOKER, 0, Shape, pRemove))
		return true;

	int BestCards = -1;
	int BestRank = -1;
	CPlayShape BestShape;
	int aBestRemove[RANK_COUNT];
	int aRemove[RANK_COUNT];
	CPlayShape Candidate;

	auto Consider = [&](bool Built, const CPlayShape &ShapeCandidate) {
		if(!Built)
			return;
		if(ShapeCandidate.m_Cards > BestCards ||
			(ShapeCandidate.m_Cards == BestCards && (BestRank < 0 || ShapeCandidate.m_MainRank < BestRank)))
		{
			BestCards = ShapeCandidate.m_Cards;
			BestRank = ShapeCandidate.m_MainRank;
			BestShape = ShapeCandidate;
			for(int Rank = 0; Rank < RANK_COUNT; Rank++)
				aBestRemove[Rank] = aRemove[Rank];
		}
	};

		// Sequences: the longest run that the counts support, for each family. For
		// an airplane, every consecutive core inside the run is tried, because a
		// shorter core can leave cards that become its wings and therefore sheds
		// more than the longest core with no usable wing.
		for(int Family = 0; Family < 3; Family++)
		{
			const int PerRank = Family == 0 ? 1 : (Family == 1 ? 2 : 3);
			const ECombination Base = Family == 0 ? COMBO_STRAIGHT : (Family == 1 ? COMBO_PAIR_STRAIGHT : COMBO_AIRPLANE);
			const int MinLength = Family == 0 ? MIN_STRAIGHT : (Family == 1 ? MIN_PAIR_STRAIGHT : MIN_AIRPLANE);
			for(int Start = 0; Start <= SEQUENCE_TOP_RANK;)
			{
				if(pCounts[Start] < PerRank)
				{
					Start++;
					continue;
				}
				int End = Start;
				while(End + 1 <= SEQUENCE_TOP_RANK && pCounts[End + 1] >= PerRank)
					End++;
				const int RunLength = End - Start + 1;
				if(RunLength >= MinLength)
				{
					if(Base == COMBO_AIRPLANE)
					{
						// Longest core first, then every shifted core of each length.
						for(int Length = RunLength; Length >= MIN_AIRPLANE; Length--)
						{
							for(int CoreStart = Start; CoreStart + Length - 1 <= End; CoreStart++)
							{
								const int Main = CoreStart + Length - 1;
								Consider(BuildCombination(pCounts, COMBO_AIRPLANE_PAIR, Main, Length, Candidate, aRemove), Candidate);
								Consider(BuildCombination(pCounts, COMBO_AIRPLANE_SINGLE, Main, Length, Candidate, aRemove), Candidate);
								Consider(BuildCombination(pCounts, COMBO_AIRPLANE, Main, Length, Candidate, aRemove), Candidate);
							}
						}
					}
					else
					{
						Consider(BuildCombination(pCounts, Base, End, RunLength, Candidate, aRemove), Candidate);
					}
				}
				Start = End + 1;
			}
		}

	// Trios, with the wings that fit.
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		Consider(BuildCombination(pCounts, COMBO_TRIO_PAIR, Rank, 0, Candidate, aRemove), Candidate);
		Consider(BuildCombination(pCounts, COMBO_TRIO_SINGLE, Rank, 0, Candidate, aRemove), Candidate);
		Consider(BuildCombination(pCounts, COMBO_TRIO, Rank, 0, Candidate, aRemove), Candidate);
	}
	// Quads with wings are worth leading when the wings are otherwise dead cards.
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		Consider(BuildCombination(pCounts, COMBO_FOUR_TWO_PAIRS, Rank, 0, Candidate, aRemove), Candidate);
		Consider(BuildCombination(pCounts, COMBO_FOUR_TWO_SINGLES, Rank, 0, Candidate, aRemove), Candidate);
	}
	// Pairs and singles last: they shed the fewest cards.
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		Consider(BuildCombination(pCounts, COMBO_PAIR, Rank, 0, Candidate, aRemove), Candidate);
		Consider(BuildCombination(pCounts, COMBO_SINGLE, Rank, 0, Candidate, aRemove), Candidate);
	}

	if(BestCards > 0)
	{
		Shape = BestShape;
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			pRemove[Rank] = aBestRemove[Rank];
		return true;
	}
	return false;
}

// The simulated position: rank counts per seat, never cards. Suits do not matter
// to the rules, so counts are enough and the whole playout runs without a single
// allocation.
struct CSimPosition
{
	int m_SeatCount = 3;
	int m_aCounts[MAX_SEATS][RANK_COUNT] = {};
	CPlayShape m_LastPlay;
	int m_LastPlaySeat = -1;
	bool m_RoundOpen = true;
	int m_ConsecutivePasses = 0;
	int m_CurrentSeat = 0;
	int m_LandlordSeat = -1;
	int m_WinnerSeat = -1;
};

int HandCards(const CSimPosition &Position, int Seat)
{
	return CountTotal(Position.m_aCounts[Seat]);
}

void RemoveShape(CSimPosition &Position, int Seat, const int *pRemove)
{
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		Position.m_aCounts[Seat][Rank] -= pRemove[Rank];
}

void ApplySimPass(CSimPosition &Position, int Seat)
{
	Position.m_ConsecutivePasses++;
	if(Position.m_ConsecutivePasses >= Position.m_SeatCount - 1)
	{
		const int Leader = Position.m_LastPlaySeat >= 0 ? Position.m_LastPlaySeat : Seat;
		Position.m_RoundOpen = true;
		Position.m_LastPlay = CPlayShape();
		Position.m_LastPlaySeat = -1;
		Position.m_ConsecutivePasses = 0;
		Position.m_CurrentSeat = Leader;
	}
	else
	{
		Position.m_CurrentSeat = (Seat + 1) % Position.m_SeatCount;
	}
}

void ApplySimPlay(CSimPosition &Position, int Seat, const CPlayShape &Shape, const int *pRemove)
{
	RemoveShape(Position, Seat, pRemove);
	Position.m_LastPlay = Shape;
	Position.m_LastPlaySeat = Seat;
	Position.m_RoundOpen = false;
	Position.m_ConsecutivePasses = 0;
	if(HandCards(Position, Seat) == 0)
	{
		Position.m_WinnerSeat = Seat;
		return;
	}
	Position.m_CurrentSeat = (Seat + 1) % Position.m_SeatCount;
}

bool IsTeammate(int A, int B, int LandlordSeat)
{
	if(A < 0 || B < 0 || A == B)
		return false;
	return A != LandlordSeat && B != LandlordSeat;
}

// True when an opponent of Seat is one or two cards from winning.
bool OpponentNearWin(const CSimPosition &Position, int Seat)
{
	for(int Other = 0; Other < Position.m_SeatCount; Other++)
	{
		if(Other == Seat || IsTeammate(Other, Seat, Position.m_LandlordSeat))
			continue;
		const int Cards = HandCards(Position, Other);
		if(Cards > 0 && Cards <= 2)
			return true;
	}
	return false;
}

// One policy step inside a playout. It is a heuristic rollout policy, not a
// search: the point of the playout is to reach a plausible end position, and the
// strength of the level comes from averaging many of them.
CPlayShape SelectSimPlay(CSimPosition &Position, int Seat, CPrng &Rng, double Noise, bool &Passed, bool Expert)
{
	Passed = false;
	CPlayShape Shape;
	int aRemove[RANK_COUNT];
	const int *pCounts = Position.m_aCounts[Seat];

	if(Position.m_RoundOpen)
	{
		if(!FindLead(pCounts, Shape, aRemove))
		{
			Passed = true;
			return Shape;
		}
		// Handing the lead back is never allowed, so a lead is always played.
		ApplySimPlay(Position, Seat, Shape, aRemove);
		return Shape;
	}

	// Following. A teammate that is about to finish is left alone, and a costly
	// bomb is held back unless the opponent is close enough to win first.
	const bool MateLeads = IsTeammate(Position.m_LastPlaySeat, Seat, Position.m_LandlordSeat);
	if(MateLeads && Position.m_LastPlaySeat >= 0)
	{
		const int MateCards = HandCards(Position, Position.m_LastPlaySeat);
		const int KeepThreshold = Expert ? 5 : 3;
		if(MateCards > 0 && MateCards <= KeepThreshold)
		{
			Passed = true;
			return Shape;
		}
	}

	if(!FindResponse(pCounts, Position.m_LastPlay, Shape, aRemove))
	{
		Passed = true;
		return Shape;
	}

	// If the response itself finishes our hand, take it, including a bomb.
	bool WinsNow = true;
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		if(pCounts[Rank] - aRemove[Rank] != 0)
		{
			WinsNow = false;
			break;
		}
	}
	if(WinsNow)
	{
		ApplySimPlay(Position, Seat, Shape, aRemove);
		return Shape;
	}

	const bool Bomb = Shape.m_Combination == COMBO_BOMB || Shape.m_Combination == COMBO_ROCKET;
	if(Bomb && !OpponentNearWin(Position, Seat))
	{
		// Keep the bomb unless the game would end without it. The expert policy
		// saves bombs more consistently when no opponent is close to winning.
		if(Rng.Unit() < (Expert ? 0.9 : 0.65))
		{
			Passed = true;
			return Shape;
		}
	}
	else if(Noise > 0.0 && Rng.Unit() < Noise * (Expert ? 0.2 : 0.35))
	{
		// Occasional deliberate pass, so two playouts of the same world do not
		// trace the same line.
		Passed = true;
		return Shape;
	}

	ApplySimPlay(Position, Seat, Shape, aRemove);
	return Shape;
}

// Landlord perspective value of a position, in [-1, 1]. A finished hand is worth
// a full point; a truncated one is scored by how many plays each side still
// needs, because the side that needs fewer is the side that wins.
double LandlordAdvantage(const CSimPosition &Position, bool Expert = false)
{
	if(Position.m_LandlordSeat < 0)
		return 0.0;
	if(Position.m_WinnerSeat >= 0)
		return Position.m_WinnerSeat == Position.m_LandlordSeat ? 1.0 : -1.0;

	const int LandlordPlays = EstimateFromCounts(Position.m_aCounts[Position.m_LandlordSeat]);
	int FarmerPlays = 99;
	int FarmerCards = 0;
	for(int Seat = 0; Seat < Position.m_SeatCount; Seat++)
	{
		if(Seat == Position.m_LandlordSeat)
			continue;
		const int Plays = EstimateFromCounts(Position.m_aCounts[Seat]);
		if(Plays < FarmerPlays)
		{
			FarmerPlays = Plays;
			FarmerCards = HandCards(Position, Seat);
		}
	}
	const double Difference = static_cast<double>(FarmerPlays - LandlordPlays);
	double Value = std::max(-0.95, std::min(0.95, Difference / 6.0));
	if(!Expert)
		return Value;

	// The expert level evaluates both camps, not only the landlord side. Control
	// cards (twos, jokers and bombs) turn a remaining play count into a forced
	// lead, and a near-finished farmer is worth more when it still has the turn.
	auto CampControl = [&](bool LandlordCamp) -> double {
		double Control = 0.0;
		for(int Seat = 0; Seat < Position.m_SeatCount; Seat++)
		{
			if((Seat == Position.m_LandlordSeat) != LandlordCamp)
				continue;
			for(int Rank = RANK_TWO; Rank < RANK_COUNT; Rank++)
				Control += 0.08 * Position.m_aCounts[Seat][Rank];
			for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			{
				if(Position.m_aCounts[Seat][Rank] == 4)
					Control += 0.35;
			}
		}
		return Control;
	};
	const double LandlordControl = CampControl(true);
	const double FarmerControl = CampControl(false);
	Value += LandlordControl - FarmerControl;
	if(Position.m_LastPlaySeat >= 0)
	{
		const bool LeaderIsLandlord = Position.m_LastPlaySeat == Position.m_LandlordSeat;
		Value += LeaderIsLandlord ? 0.06 : -0.06;
	}
	if(FarmerCards > 0 && FarmerCards <= 2)
		Value -= 0.12;
	return std::max(-0.98, std::min(0.98, Value));
}

struct CPlayoutResult
{
	double m_Value = 0.0;
	int m_Depth = 0;
	int m_Nodes = 0;
	bool m_BudgetHit = false;
};

// Plays the position forward until somebody wins, the depth cap is reached, or
// the node budget runs out. The depth cap keeps one decision inside a server tick
// budget; the budget is the hard stop shared by every candidate.
CPlayoutResult RunPlayout(CSimPosition Position, CPrng &Rng, int OurSeat, int MaxDepth, double Noise,
	int NodeBudget, int NodesSoFar, bool Expert = false)
{
	CPlayoutResult Result;
	int Nodes = NodesSoFar;
	int Depth = 0;
	while(Position.m_WinnerSeat < 0 && Depth < MaxDepth)
	{
		if(Nodes >= NodeBudget)
		{
			Result.m_BudgetHit = true;
			break;
		}
		const int Seat = Position.m_CurrentSeat;
		bool Passed = false;
		SelectSimPlay(Position, Seat, Rng, Noise, Passed, Expert);
		if(Passed)
			ApplySimPass(Position, Seat);
		Nodes++;
		Depth++;
	}

	double Value = LandlordAdvantage(Position, Expert);
	if(OurSeat != Position.m_LandlordSeat)
		Value = -Value;
	Result.m_Value = Value;
	Result.m_Depth = Depth;
	Result.m_Nodes = Nodes;
	return Result;
}

// A world is one guess at what the other hands hold, in rank counts. The cards
// come from the unseen pool, and the public history rules out guesses that cannot
// be true.
struct CWorld
{
	int m_aCounts[MAX_SEATS][RANK_COUNT] = {};
};

bool BuildUnseenPool(const CBotObservation &Observation, CCardList &Pool)
{
	CCardList Remaining = StandardDeck();
	auto Remove = [&Remaining](const CCard &Card) {
		auto It = std::find(Remaining.begin(), Remaining.end(), Card);
		if(It != Remaining.end())
			Remaining.erase(It);
	};

	for(const CCard &Card : Observation.m_Hand)
		Remove(Card);
	for(const CActionRecord &Record : Observation.m_aHistory)
	{
		if(Record.m_Type != EActionType::PLAY)
			continue;
		for(const CCard &Card : Record.m_Cards)
			Remove(Card);
	}

	int OthersTotal = 0;
	for(int Seat = 0; Seat < Observation.m_SeatCount; Seat++)
	{
		if(Seat == Observation.m_Seat)
			continue;
		if(Observation.m_aHandCounts[Seat] < 0)
			return false;
		OthersTotal += Observation.m_aHandCounts[Seat];
	}
	if(static_cast<int>(Remaining.size()) != OthersTotal)
		return false;

	Pool = Remaining;
	return true;
}

bool AssignWorld(const CBotObservation &Observation, const CCardList &Pool, CPrng &Rng, CWorld &World)
{
	CCardList Shuffled = Pool;
	ShuffleAny(Shuffled, Rng);

	size_t Index = 0;
	for(int Offset = 1; Offset < Observation.m_SeatCount; Offset++)
	{
		const int Seat = (Observation.m_Seat + Offset) % Observation.m_SeatCount;
		const int Count = Observation.m_aHandCounts[Seat];
		if(Count < 0 || Index + static_cast<size_t>(Count) > Shuffled.size())
			return false;
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			World.m_aCounts[Seat][Rank] = 0;
		for(int Card = 0; Card < Count; Card++)
			World.m_aCounts[Seat][Shuffled[Index + Card].m_Rank]++;
		Index += static_cast<size_t>(Count);
	}
	CountCards(Observation.m_Hand, World.m_aCounts[Observation.m_Seat]);
	return Index == Shuffled.size();
}

// The play that was on the table in front of every recorded action, and whether
// that action was a lead, replayed from the record.
struct CHistoryContext
{
	std::vector<CPlayShape> m_aPrevious;
	std::vector<char> m_aLeading;
};

void ComputeHistoryContext(const std::vector<CActionRecord> &History, int SeatCount, CHistoryContext &Out)
{
	Out.m_aPrevious.assign(History.size(), CPlayShape());
	Out.m_aLeading.assign(History.size(), 0);

	CPlayShape Last;
	int ConsecutivePasses = 0;
	bool RoundOpen = true;
	for(size_t Index = 0; Index < History.size(); Index++)
	{
		const CActionRecord &Record = History[Index];
		Out.m_aPrevious[Index] = Last;
		Out.m_aLeading[Index] = RoundOpen ? 1 : 0;
		if(Record.m_Type == EActionType::PASS)
		{
			ConsecutivePasses++;
			if(ConsecutivePasses >= SeatCount - 1)
			{
				RoundOpen = true;
				Last = CPlayShape();
				ConsecutivePasses = 0;
			}
			continue;
		}
		if(Record.m_Type != EActionType::PLAY)
			continue;
		const CPlay Play = EvaluatePlay(Record.m_Cards);
		if(!Play.IsValid())
			continue;
		Last = ShapeOf(Play);
		RoundOpen = false;
		ConsecutivePasses = 0;
	}
}

// True when the guessed hands contradict something the table saw. Two kinds of
// evidence are used:
//   - a seat that passed while leading is impossible, because leading requires a
//     play;
//   - with `PassImpliesNoBeat`, a seat that passed on a play it could have beaten
//     is treated as impossible. That is an assumption about competent play, not a
//     rule: a player may pass on purpose, so the caller can turn it off and accept
//     a wider set of worlds.
bool WorldMatchesHistory(const CBotObservation &Observation, const CWorld &World, bool PassImpliesNoBeat)
{
	if(Observation.m_aHistory.empty())
		return true;

	CHistoryContext Context;
	ComputeHistoryContext(Observation.m_aHistory, Observation.m_SeatCount, Context);

	int aCounts[MAX_SEATS][RANK_COUNT];
	for(int Seat = 0; Seat < Observation.m_SeatCount; Seat++)
	{
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			aCounts[Seat][Rank] = World.m_aCounts[Seat][Rank];
	}

	for(size_t Reverse = Observation.m_aHistory.size(); Reverse > 0; Reverse--)
	{
		const size_t Index = Reverse - 1;
		const CActionRecord &Record = Observation.m_aHistory[Index];
		if(Record.m_Seat < 0 || Record.m_Seat >= Observation.m_SeatCount)
			continue;
		if(Record.m_Type == EActionType::PLAY)
		{
			// Walking backwards, a card played at this point was still in the
			// hand, so it is added back before earlier records are checked.
			for(const CCard &Card : Record.m_Cards)
				aCounts[Record.m_Seat][Card.m_Rank]++;
			continue;
		}
		if(Record.m_Type != EActionType::PASS)
			continue;
		// A pass can only be recorded while following, so a lead flag here means
		// the record and the rules disagree and the world cannot be judged.
		if(Context.m_aLeading[Index])
			return false;
		if(!PassImpliesNoBeat)
			continue;
		if(HasOrdinaryResponse(aCounts[Record.m_Seat], Context.m_aPrevious[Index]))
			return false;
	}
	return true;
}

CSimPosition MakeSimPosition(const CBotObservation &Observation, const CWorld &World)
{
	CSimPosition Position;
	Position.m_SeatCount = Observation.m_SeatCount;
	for(int Seat = 0; Seat < Observation.m_SeatCount; Seat++)
	{
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			Position.m_aCounts[Seat][Rank] = World.m_aCounts[Seat][Rank];
	}
	Position.m_LastPlay = ShapeOf(Observation.m_LastPlay);
	Position.m_LastPlaySeat = Observation.m_LastPlaySeat;
	Position.m_RoundOpen = Observation.m_RoundOpen;
	Position.m_CurrentSeat = Observation.m_Seat;
	Position.m_LandlordSeat = Observation.m_LandlordSeat;
	return Position;
}

// Score of one play for the heuristic, in "turns still needed" units. Everything
// the heuristic compares is expressed this way, which keeps the weights
// interpretable and lets a test pin the ordering.
double ScorePlay(const CCardList &Hand, const CPlay &Play, bool Leading, const int aHandCounts[MAX_SEATS],
	int Seat, int LandlordSeat, int SeatCount)
{
	const CCardList Rest = RemoveCards(Hand, Play.m_Cards);
	const int RemainingAfter = EstimateRemainingPlays(Rest);

	// Fewer turns left is better. A hundred points makes winning now dominate
	// every other term.
	double Value = -static_cast<double>(RemainingAfter);
	if(Rest.empty())
		Value += 100.0;

	// Shedding matters beyond the play count, and spending a control card costs a
	// little, because that card is what wins the lead back later.
	Value += 0.10 * static_cast<double>(Play.m_Cards.size());
	Value -= 0.02 * static_cast<double>(Play.m_MainRank);

	// A bomb is a resource, not a normal play.
	if(Play.m_Combination == COMBO_BOMB || Play.m_Combination == COMBO_ROCKET)
	{
		bool Near = false;
		for(int Other = 0; Other < SeatCount; Other++)
		{
			if(Other == Seat || IsTeammate(Other, Seat, LandlordSeat))
				continue;
			if(aHandCounts[Other] > 0 && aHandCounts[Other] <= 2)
				Near = true;
		}
		Value -= Near ? 0.25 : 1.3;
	}

	// Leading a small single hands a one card opponent the win.
	if(Leading && Play.m_Combination == COMBO_SINGLE)
	{
		for(int Other = 0; Other < SeatCount; Other++)
		{
			if(Other == Seat || IsTeammate(Other, Seat, LandlordSeat))
				continue;
			if(aHandCounts[Other] == 1 && Play.m_MainRank < RANK_TWO)
			Value -= 1.2;
		}
	}
	return Value;
}

// Value of letting the current play stand.
double ScorePass(const CCardList &Hand, int LastPlaySeat, const int aHandCounts[MAX_SEATS], int Seat,
	int LandlordSeat)
{
	double Value = -static_cast<double>(EstimateRemainingPlays(Hand));
	if(LastPlaySeat < 0)
		return Value - 2.0;

	if(IsTeammate(LastPlaySeat, Seat, LandlordSeat))
	{
		// Passing to a teammate costs nothing: the side keeps the lead, and a
		// teammate about to finish should be left alone.
		if(aHandCounts[LastPlaySeat] > 0 && aHandCounts[LastPlaySeat] <= 3)
			Value += 1.5;
		return Value;
	}
	return Value - 0.9;
}

// Structural view shared by both levels: the hand being decided for, the counts
// of every hand on the table, and the seats.
struct CDecisionContext
{
	CCardList m_Hand;
	int m_aHandCounts[MAX_SEATS] = {};
	int m_Seat = 0;
	int m_LandlordSeat = -1;
	int m_SeatCount = 3;
};
CDecisionContext MakeDecisionContext(const CBotObservation &Observation)
{
	CDecisionContext Context;
	Context.m_Hand = Observation.m_Hand;
	Context.m_Seat = Observation.m_Seat;
	Context.m_LandlordSeat = Observation.m_LandlordSeat;
	Context.m_SeatCount = Observation.m_SeatCount;
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
		Context.m_aHandCounts[Seat] = Seat < Observation.m_SeatCount ? Observation.m_aHandCounts[Seat] : 0;
	return Context;
}

// The one turn decision both levels share. Returns the best action for the state
// in the observation, without any search.
CBotDecision ChooseBasicAction(const CBotObservation &Observation, uint64_t Seed)
{
	CBotDecision Decision;
	Decision.m_Level = EBotLevel::BASIC;
	Decision.m_Action = MakeAction(Observation.m_Seat, EActionType::PASS);

	switch(Observation.m_State)
	{
	case ESessionState::BIDDING:
	{
		const int Strength = HandStrength(Observation.m_Hand);
		int Desired = 0;
		if(Strength >= STRENGTH_BID_THREE)
			Desired = 3;
		else if(Strength >= STRENGTH_BID_TWO)
			Desired = 2;
		else if(Strength >= STRENGTH_BID_ONE)
			Desired = 1;
		// A bid must beat the current highest bid. Bidding above what the hand is
		// worth is worse than passing, so a hand below the next step passes.
		const int Value = Desired > Observation.m_HighestBid ? Desired : 0;
		Decision.m_Action = MakeAction(Observation.m_Seat, EActionType::BID, Value);
		return Decision;
	}
	case ESessionState::ROBBING:
	{
		const int Strength = HandStrength(Observation.m_Hand);
		const bool Rob = Observation.m_RobEnabled && Strength >= STRENGTH_ROB;
		Decision.m_Action = MakeAction(Observation.m_Seat, Rob ? EActionType::ROB : EActionType::DECLINE_ROB);
		return Decision;
	}
	case ESessionState::REVEAL:
	{
		const int Strength = HandStrength(Observation.m_Hand);
		const bool Reveal = Observation.m_CanReveal && Strength >= STRENGTH_REVEAL;
		// Declining is reported as PASS: it takes no cards and no seat parameter,
		// and the caller applies it through DeclineReveal.
		Decision.m_Action = MakeAction(Observation.m_Seat, Reveal ? EActionType::REVEAL : EActionType::PASS);
		return Decision;
	}
	case ESessionState::PLAYING:
		break;
	default:
		return Decision;
	}

	const CDecisionContext Context = MakeDecisionContext(Observation);
	const std::vector<CPlay> Responses = LegalResponses(Observation.m_Hand,
		Observation.m_RoundOpen ? CPlay() : Observation.m_LastPlay);
	int Best = -1;
	double BestScore = 0.0;
	for(size_t Index = 0; Index < Responses.size(); Index++)
	{
		const double Score = ScorePlay(Observation.m_Hand, Responses[Index], Observation.m_RoundOpen,
			Context.m_aHandCounts, Context.m_Seat, Context.m_LandlordSeat, Context.m_SeatCount);
		if(Best < 0 || Score > BestScore)
		{
			Best = static_cast<int>(Index);
			BestScore = Score;
		}
	}
	if(!Observation.m_RoundOpen)
	{
		const double PassScore = ScorePass(Observation.m_Hand, Observation.m_LastPlaySeat,
			Context.m_aHandCounts, Context.m_Seat, Context.m_LandlordSeat);
		if(Best < 0 || PassScore > BestScore)
		{
			Decision.m_Action = MakeAction(Observation.m_Seat, EActionType::PASS);
			Decision.m_Value = PassScore;
			return Decision;
		}
	}
	if(Best < 0)
	{
		Decision.m_Action = MakeAction(Observation.m_Seat, EActionType::PASS);
		return Decision;
	}

	// A small deterministic wobble keeps two equal hands from producing byte
	// identical play across seats. It only accepts an alternative that scores
	// within a narrow band, so it never throws a winning play or a bomb away.
	CPrng Rng(MixSeed(Seed, static_cast<uint64_t>(Observation.m_Seat) + 1));
	if(Rng.Below(4) == 0 && Responses.size() > 1)
	{
		const int Alternative = Rng.Below(static_cast<int>(Responses.size()));
		const double AlternativeScore = ScorePlay(Observation.m_Hand, Responses[Alternative],
			Observation.m_RoundOpen, Context.m_aHandCounts, Context.m_Seat,
			Context.m_LandlordSeat, Context.m_SeatCount);
		if(BestScore - AlternativeScore < 0.35 && BestScore - AlternativeScore > -0.35)
		{
			Best = Alternative;
			BestScore = AlternativeScore;
		}
	}
	Decision.m_Action = MakeAction(Observation.m_Seat, EActionType::PLAY, 0, Responses[Best].m_Cards);
	Decision.m_Value = BestScore;
	return Decision;
}

// Root candidates, ordered so the heuristic best comes first. The list is capped
// because every candidate costs a full set of playouts.
struct CRootCandidate
{
	CPlay m_Play;
	bool m_Pass = false;
};

std::vector<CRootCandidate> BuildRootCandidates(const CBotObservation &Observation,
	const CBotSearchSettings &Settings)
{
	std::vector<CRootCandidate> Candidates;
	const std::vector<CPlay> Responses = LegalResponses(Observation.m_Hand,
		Observation.m_RoundOpen ? CPlay() : Observation.m_LastPlay);
	if(Responses.empty())
	{
		if(!Observation.m_RoundOpen)
			Candidates.push_back({CPlay(), true});
		return Candidates;
	}

	const CDecisionContext Context = MakeDecisionContext(Observation);
	std::vector<std::pair<double, int>> Ranked;
	Ranked.reserve(Responses.size());
	for(size_t Index = 0; Index < Responses.size(); Index++)
		Ranked.push_back({ScorePlay(Observation.m_Hand, Responses[Index], Observation.m_RoundOpen,
							 Context.m_aHandCounts, Context.m_Seat, Context.m_LandlordSeat,
							 Context.m_SeatCount),
			static_cast<int>(Index)});
	std::stable_sort(Ranked.begin(), Ranked.end(),
		[](const std::pair<double, int> &Left, const std::pair<double, int> &Right) {
			if(Left.first != Right.first)
				return Left.first > Right.first;
			return Left.second < Right.second;
		});

	const int Limit = std::max(1, Settings.m_MaxCandidates);
	int BestBomb = -1;
	for(const auto &Entry : Ranked)
	{
		const CPlay &Play = Responses[Entry.second];
		if(Play.m_Combination == COMBO_BOMB || Play.m_Combination == COMBO_ROCKET)
		{
			BestBomb = Entry.second;
			break;
		}
	}

	int Taken = 0;
	bool BombTaken = false;
	for(const auto &Entry : Ranked)
	{
		if(Taken >= Limit)
			break;
		const CPlay &Play = Responses[Entry.second];
		Candidates.push_back({Play, false});
		Taken++;
		if(Play.m_Combination == COMBO_BOMB || Play.m_Combination == COMBO_ROCKET)
			BombTaken = true;
	}
	// A bomb often ranks far down the heuristic list and would be cut off, yet
	// sitting on a bomb in a lost position is the mistake the search exists to
	// avoid. Keep one bomb candidate whenever the hand has one.
	if(!BombTaken && BestBomb >= 0)
		Candidates.back() = {Responses[BestBomb], false};

	if(!Observation.m_RoundOpen)
		Candidates.push_back({CPlay(), true});
	return Candidates;
}

// Aggregate of all playouts of one root candidate.
struct CCandidateValue
{
	double m_Sum = 0.0;
	int m_Count = 0;
	double Mean() const { return m_Count > 0 ? m_Sum / static_cast<double>(m_Count) : -1e9; }
};

CBotDecision ChooseAdvancedAction(const CBotObservation &Observation, EBotLevel Level,
	const CBotSearchSettings &Settings, uint64_t Seed)
{
	CBotDecision Decision;
	Decision.m_Level = Level;
	Decision.m_Action = MakeAction(Observation.m_Seat, EActionType::PASS);

	if(Observation.m_State != ESessionState::PLAYING || Observation.m_LandlordSeat < 0 ||
		Settings.m_Worlds <= 0 || Settings.m_MaxDepth <= 0 || Settings.m_NodeBudget <= 0)
	{
		// Bidding, robbing and the reveal are single decisions with no unseen
		// card to sample, so the heuristic answer is already the best available.
		CBotDecision Basic = ChooseBasicAction(Observation, Seed);
		Basic.m_Level = Level;
		if(Observation.m_State == ESessionState::PLAYING)
		{
			Basic.m_FellBack = true;
			Basic.m_FallbackReason = Observation.m_Seat < 0 || Observation.m_Seat >= Observation.m_SeatCount ||
								Observation.m_LandlordSeat < 0 ?
							EBotFallbackReason::INVALID_OBSERVATION :
							EBotFallbackReason::INVALID_SETTINGS;
		}
		return Basic;
	}

	const std::vector<CRootCandidate> Candidates = BuildRootCandidates(Observation, Settings);
	if(Candidates.empty())
	{
		CBotDecision Basic = ChooseBasicAction(Observation, Seed);
		Basic.m_Level = Level;
		Basic.m_FellBack = true;
		Basic.m_FallbackReason = EBotFallbackReason::NO_CANDIDATES;
		return Basic;
	}
	Decision.m_Candidates = static_cast<int>(Candidates.size());

	CCardList Pool;
	if(!BuildUnseenPool(Observation, Pool))
	{
		CBotDecision Basic = ChooseBasicAction(Observation, Seed);
		Basic.m_Level = Level;
		Basic.m_Candidates = Decision.m_Candidates;
		Basic.m_FellBack = true;
		Basic.m_FallbackReason = EBotFallbackReason::UNSEEN_POOL_FAILED;
		return Basic;
	}

	// Two passes over world generation: the strict one first, then a relaxed one
	// when the assumption "a pass means no beatable response" rejects every
	// world. A player who passes on purpose would otherwise leave the search with
	// nothing to evaluate.
	std::vector<CWorld> Worlds;
	int Rejected = 0;
	for(int Pass = 0; Pass < 2 && Worlds.empty(); Pass++)
	{
		if(Pass == 1 && !Settings.m_PassImpliesNoBeat)
			break;
		const int Attempts = std::max(Settings.m_Worlds * 4, Settings.m_Worlds + 4);
		for(int Attempt = 0; Attempt < Attempts && static_cast<int>(Worlds.size()) < Settings.m_Worlds; Attempt++)
		{
			CPrng Rng(MixSeed(MixSeed(Seed, static_cast<uint64_t>(Attempt) + 1), 0x5EED));
			CWorld World;
			if(!AssignWorld(Observation, Pool, Rng, World))
			{
				Rejected++;
				continue;
			}
			if(!WorldMatchesHistory(Observation, World, Pass == 0 && Settings.m_PassImpliesNoBeat))
			{
				Rejected++;
				continue;
			}
			Worlds.push_back(World);
		}
	}
	if(Worlds.empty())
	{
		CBotDecision Basic = ChooseBasicAction(Observation, Seed);
		Basic.m_Level = Level;
		Basic.m_Candidates = Decision.m_Candidates;
		Basic.m_RejectedWorlds = Rejected;
		Basic.m_FellBack = true;
		Basic.m_FallbackReason = EBotFallbackReason::NO_WORLDS;
		return Basic;
	}
	Decision.m_Worlds = static_cast<int>(Worlds.size());
	Decision.m_RejectedWorlds = Rejected;

	std::vector<CCandidateValue> Values(Candidates.size());
	const int Playouts = std::max(1, Settings.m_PlayoutsPerWorld);
	int Nodes = 0;
	int MaxDepthReached = 0;
	bool BudgetHit = false;

	const bool Fair = Level == EBotLevel::EXPERT || Settings.m_FairScheduling;
	auto RunUnit = [&](int WorldIndex, int CandidateIndex, int Playout) -> bool {
		if(Nodes >= Settings.m_NodeBudget)
			return true;
		const CRootCandidate &Candidate = Candidates[CandidateIndex];
		CPrng Rng(MixSeed(MixSeed(Seed, WorldIndex * 131 + CandidateIndex * 17 + Playout + 1), 0xA11CE));
		CSimPosition Position = MakeSimPosition(Observation, Worlds[WorldIndex]);
		if(Candidate.m_Pass)
		{
			if(Position.m_RoundOpen)
				return false;
			ApplySimPass(Position, Observation.m_Seat);
		}
		else
		{
			const CPlayShape Shape = ShapeOf(Candidate.m_Play);
			int aRemove[RANK_COUNT];
			ClearRemove(aRemove);
			for(const CCard &Card : Candidate.m_Play.m_Cards)
				aRemove[Card.m_Rank]++;
			ApplySimPlay(Position, Observation.m_Seat, Shape, aRemove);
		}

		const double Noise = Playout == 0 ? 0.0 : (Level == EBotLevel::EXPERT ? 0.3 : 0.55);
		const CPlayoutResult Result = RunPlayout(Position, Rng, Observation.m_Seat,
			Settings.m_MaxDepth, Noise, Settings.m_NodeBudget, Nodes, Level == EBotLevel::EXPERT);
		Nodes = Result.m_Nodes;
		MaxDepthReached = std::max(MaxDepthReached, Result.m_Depth);
		Values[CandidateIndex].m_Sum += Result.m_Value;
		Values[CandidateIndex].m_Count++;
		Decision.m_Simulations++;
		return Result.m_BudgetHit;
	};
	if(Fair)
	{
		const int TotalStreams = static_cast<int>(Worlds.size()) * Playouts;
		for(int Stream = 0; Stream < TotalStreams && !BudgetHit; Stream++)
		{
			const int WorldIndex = Stream / Playouts;
			const int Playout = Stream % Playouts;
			for(int CandidateIndex = 0; CandidateIndex < static_cast<int>(Candidates.size()) && !BudgetHit; CandidateIndex++)
				BudgetHit = RunUnit(WorldIndex, CandidateIndex, Playout);
		}
	}
	else
	{
		for(size_t WorldIndex = 0; WorldIndex < Worlds.size() && !BudgetHit; WorldIndex++)
		{
			for(size_t CandidateIndex = 0; CandidateIndex < Candidates.size() && !BudgetHit; CandidateIndex++)
			{
				for(int Playout = 0; Playout < Playouts && !BudgetHit; Playout++)
					BudgetHit = RunUnit(static_cast<int>(WorldIndex), static_cast<int>(CandidateIndex), Playout);
			}
		}
	}

	// Only candidates that were actually played out can win. When the budget ran
	// out early the tail of the list may be unplayed, and picking it on a zero
	// count would prefer the unknown over the measured.
	int Best = -1;
	for(size_t Index = 0; Index < Candidates.size(); Index++)
	{
		if(Values[Index].m_Count == 0)
			continue;
		if(Best < 0 || Values[Index].Mean() > Values[Best].Mean())
			Best = static_cast<int>(Index);
	}
	if(Best < 0)
	{
		CBotDecision Basic = ChooseBasicAction(Observation, Seed);
		Basic.m_Level = Level;
		Basic.m_Candidates = Decision.m_Candidates;
		Basic.m_Worlds = Decision.m_Worlds;
		Basic.m_RejectedWorlds = Decision.m_RejectedWorlds;
		Basic.m_FellBack = true;
		Basic.m_FallbackReason = EBotFallbackReason::NO_ACTION;
		return Basic;
	}

	Decision.m_Nodes = Nodes;
	Decision.m_MaxDepthReached = MaxDepthReached;
	Decision.m_UsedSearch = true;
	// A truncated search is usable but weaker, so it is reported rather than
	// presented as a full run.
	Decision.m_FellBack = BudgetHit && Values[Best].m_Count < Playouts * static_cast<int>(Worlds.size());
	Decision.m_Value = Values[Best].Mean();
	const CRootCandidate &Chosen = Candidates[Best];
	Decision.m_Action = Chosen.m_Pass ? MakeAction(Observation.m_Seat, EActionType::PASS) :
										MakeAction(Observation.m_Seat, EActionType::PLAY, 0, Chosen.m_Play.m_Cards);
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
	// Fewer plays than the card count suggests means a well formed hand; the
	// control cards are what turns a good hand into one that keeps the lead. Both
	// terms are in the same rough unit, so the thresholds stay integers.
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
	if(Level == EBotLevel::EXPERT)
	{
		std::shared_ptr<const CBotNeuralModel> pModel = GetGlobalExpertModel();
		if(pModel && pModel->HasPhaseModels())
		{
			float aEv[2] = {};
			float aWp[2] = {};
			if(pModel->EvaluateDouble(Observation, aEv, aWp) &&
				std::isfinite(aEv[0]) && std::isfinite(aEv[1]) && std::isfinite(aWp[1]))
			{
				return (aEv[1] > aEv[0] + 0.50f) && (aWp[1] >= 0.58f);
			}
		}
	}
	const int Strength = HandStrength(Observation.m_Hand);
	// Doubling doubles only this farmer's own stake, so a weak hand must not
	// double and a strong one should. The advanced and expert levels are stricter
	// because their play is better and the stake it risks is the same.
	return Strength >= STRENGTH_DOUBLE + (Level == EBotLevel::BASIC ? 0 : (Level == EBotLevel::ADVANCED ? 2 : 3));
}

namespace
{
bool ChooseExpertPhaseAction(const CBotObservation &Observation, CBotDecision &OutDecision)
{
	std::shared_ptr<const CBotNeuralModel> pModel = GetGlobalExpertModel();
	if(!pModel || !pModel->HasPhaseModels())
		return false;

	constexpr float WP_BONUS = 0.8f;
	constexpr double ROB_EV_MARGIN = 0.30;
	constexpr double REVEAL_EV_MARGIN = 0.80;
	constexpr float REVEAL_WP_MIN = 0.65f;
	OutDecision = CBotDecision();
	OutDecision.m_Level = EBotLevel::EXPERT;

	if(Observation.m_State == ESessionState::BIDDING)
	{
		float aEv[4] = {};
		float aWp[4] = {};
		if(!pModel->EvaluateBid(Observation, aEv, aWp))
			return false;
		int Best = 0;
		double BestScore = -1e18;
		int Candidates = 0;
		for(int Action = 0; Action <= 3; Action++)
		{
			if(Action > 0 && Action <= Observation.m_HighestBid)
				continue;
			if(!std::isfinite(aEv[Action]) || !std::isfinite(aWp[Action]))
				return false;
			const double Score = static_cast<double>(aEv[Action]) +
				static_cast<double>(WP_BONUS) * (static_cast<double>(aWp[Action]) - 0.5);
			if(Candidates == 0 || Score > BestScore)
			{
				Best = Action;
				BestScore = Score;
			}
			Candidates++;
		}
		OutDecision.m_Action = MakeAction(Observation.m_Seat, EActionType::BID, Best);
		OutDecision.m_Candidates = Candidates;
		OutDecision.m_Value = BestScore;
		return true;
	}
	if(Observation.m_State == ESessionState::ROBBING)
	{
		if(!Observation.m_RobEnabled || Observation.m_Seat == Observation.m_LandlordCandidate)
		{
			OutDecision.m_Action = MakeAction(Observation.m_Seat, EActionType::DECLINE_ROB);
			OutDecision.m_Candidates = 1;
			return true;
		}
		float aEv[2] = {};
		float aWp[2] = {};
		if(!pModel->EvaluateRob(Observation, aEv, aWp) ||
			!std::isfinite(aEv[0]) || !std::isfinite(aEv[1]) ||
			!std::isfinite(aWp[0]) || !std::isfinite(aWp[1]))
			return false;
		const double DeclineScore = static_cast<double>(aEv[0]) +
			static_cast<double>(WP_BONUS) * (static_cast<double>(aWp[0]) - 0.5);
		const double RobScore = static_cast<double>(aEv[1]) +
			static_cast<double>(WP_BONUS) * (static_cast<double>(aWp[1]) - 0.5);
		const bool DoRob = (RobScore > DeclineScore + ROB_EV_MARGIN) &&
			(static_cast<double>(aEv[1]) > static_cast<double>(aEv[0]) + ROB_EV_MARGIN);
		OutDecision.m_Action = MakeAction(Observation.m_Seat, DoRob ? EActionType::ROB : EActionType::DECLINE_ROB);
		OutDecision.m_Candidates = 2;
		OutDecision.m_Value = DoRob ? RobScore : DeclineScore;
		return true;
	}
	if(Observation.m_State == ESessionState::REVEAL)
	{
		if(!Observation.m_CanReveal || Observation.m_Seat != Observation.m_LandlordSeat)
		{
			OutDecision.m_Action = MakeAction(Observation.m_Seat, EActionType::PASS);
			OutDecision.m_Candidates = 1;
			return true;
		}
		float aEv[2] = {};
		float aWp[2] = {};
		if(!pModel->EvaluateReveal(Observation, aEv, aWp) ||
			!std::isfinite(aEv[0]) || !std::isfinite(aEv[1]) ||
			!std::isfinite(aWp[0]) || !std::isfinite(aWp[1]))
			return false;
		const double DeclineScore = static_cast<double>(aEv[0]) +
			static_cast<double>(WP_BONUS) * (static_cast<double>(aWp[0]) - 0.5);
		const double RevealScore = static_cast<double>(aEv[1]) +
			static_cast<double>(WP_BONUS) * (static_cast<double>(aWp[1]) - 0.5);
		const bool DoReveal = (RevealScore > DeclineScore + REVEAL_EV_MARGIN) &&
			(static_cast<double>(aEv[1]) > static_cast<double>(aEv[0]) + REVEAL_EV_MARGIN) &&
			(aWp[1] >= REVEAL_WP_MIN);
		OutDecision.m_Action = MakeAction(Observation.m_Seat, DoReveal ? EActionType::REVEAL : EActionType::PASS);
		OutDecision.m_Candidates = 2;
		OutDecision.m_Value = DoReveal ? RevealScore : DeclineScore;
		return true;
	}
	return false;
}
} // namespace

CBotDecision ChooseBotAction(const CBotObservation &Observation, EBotLevel Level,
	const CBotSearchSettings &Settings, uint64_t Seed)
{
	if(Observation.m_Seat < 0 || Observation.m_Seat >= Observation.m_SeatCount)
	{
		CBotDecision Decision;
		Decision.m_Level = Level;
		Decision.m_FellBack = true;
		return Decision;
	}
	if(Level == EBotLevel::EXPERT)
	{
		if(Observation.m_State == ESessionState::PLAYING)
			return ChooseExpertAction(Observation, Settings, Seed);
		CBotDecision PhaseDecision;
		if(ChooseExpertPhaseAction(Observation, PhaseDecision))
			return PhaseDecision;
		CBotDecision Decision = ChooseBasicAction(Observation, Seed);
		Decision.m_Level = Level;
		return Decision;
	}
	if(Level == EBotLevel::ADVANCED)
		return ChooseAdvancedAction(Observation, Level, Settings, Seed);
	return ChooseBasicAction(Observation, Seed);
}

} // namespace doudizhu
