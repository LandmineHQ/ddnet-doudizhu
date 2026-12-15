#include "bot_expert.h"

#include "bot_nn.h"
#include "cards.h"
#include "rules.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace doudizhu
{
namespace
{
constexpr int SEQUENCE_TOP_RANK = RANK_ACE;
constexpr int MIN_STRAIGHT = 5;
constexpr int MIN_PAIR_STRAIGHT = 3;
constexpr int MIN_AIRPLANE = 2;
// Total cards at which the sampled world is solved exactly instead of scored
// by a heuristic truncation.
constexpr int EXACT_CARDS_LIMIT = 7;
constexpr int EXACT_TABLE_SIZE = 1 << 16;
constexpr int MAX_POLICY_WING_COMBOS = 16;
constexpr int UNKNOWN = -2;

uint64_t MixSeed(uint64_t Seed, uint64_t Salt)
{
	uint64_t Z = Seed + Salt * 0xD1342543DE82EF95ULL;
	Z = (Z ^ (Z >> 33)) * 0xFF51AFD7ED558CCDULL;
	Z = (Z ^ (Z >> 33)) * 0xC4CEB9FE1A85EC53ULL;
	return Z ^ (Z >> 33);
}

class CExpertPrng
{
public:
	explicit CExpertPrng(uint64_t Seed) : m_State(Seed) {}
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
	double Unit() { return static_cast<double>(Next() >> 11) * (1.0 / 9007199254740992.0); }

private:
	uint64_t m_State;
};

template<typename T>
void ShuffleAny(std::vector<T> &Items, CExpertPrng &Rng)
{
	for(size_t Index = Items.size(); Index > 1; --Index)
	{
		const size_t Other = static_cast<size_t>(Rng.Below(static_cast<int>(Index)));
		std::swap(Items[Index - 1], Items[Other]);
	}
}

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

bool CanFollowShape(const CPlayShape &Candidate, const CPlayShape &Previous)
{
	if(!Candidate.IsValid())
		return false;
	if(!Previous.IsValid())
		return true;
	const bool CandidateRocket = Candidate.m_Combination == COMBO_ROCKET;
	const bool PreviousRocket = Previous.m_Combination == COMBO_ROCKET;
	if(PreviousRocket)
		return false;
	if(CandidateRocket)
		return true;
	const bool CandidateBomb = Candidate.m_Combination == COMBO_BOMB;
	const bool PreviousBomb = Previous.m_Combination == COMBO_BOMB;
	if(CandidateBomb || PreviousBomb)
	{
		if(CandidateBomb && PreviousBomb)
			return Candidate.m_MainRank > Previous.m_MainRank;
		return CandidateBomb;
	}
	if(Candidate.m_Combination != Previous.m_Combination ||
		Candidate.m_SequenceLength != Previous.m_SequenceLength ||
		Candidate.m_WingSize != Previous.m_WingSize ||
		Candidate.m_Cards != Previous.m_Cards)
		return false;
	return Candidate.m_MainRank > Previous.m_MainRank;
}

struct SMove
{
	CPlayShape m_Shape;
	std::array<uint8_t, RANK_COUNT> m_aRemove{};
	bool m_Pass = false;
};

int TotalFromCounts(const int *pCounts)
{
	int Sum = 0;
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		Sum += pCounts[Rank];
	return Sum;
}

int RankCount(const int *pCounts, int Rank)
{
	return Rank >= 0 && Rank < RANK_COUNT ? pCounts[Rank] : 0;
}

int EstimatePlays(const int *pSource)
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

double HandControl(const int *pCounts)
{
	double Control = 0.0;
	Control += 0.30 * RankCount(pCounts, RANK_TWO);
	Control += 0.55 * RankCount(pCounts, RANK_BLACK_JOKER);
	Control += 0.85 * RankCount(pCounts, RANK_RED_JOKER);
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		if(pCounts[Rank] == 4)
			Control += 1.05;
	}
	return Control;
}

int HandStrengthFromCounts(const int *pCounts)
{
	const int Plays = EstimatePlays(pCounts);
	const int Twos = RankCount(pCounts, RANK_TWO);
	const int Jokers = RankCount(pCounts, RANK_BLACK_JOKER) + RankCount(pCounts, RANK_RED_JOKER);
	int Bombs = 0;
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		if(pCounts[Rank] == 4)
			Bombs++;
	}
	const int Shape = 4 * (10 - Plays);
	const int Control = 3 * Twos + 5 * Jokers;
	return Shape + Control + 8 * Bombs;
}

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
	return TotalFromCounts(Position.m_aCounts[Seat]);
}

int TotalCards(const CSimPosition &Position)
{
	int Total = 0;
	for(int Seat = 0; Seat < Position.m_SeatCount; Seat++)
		Total += HandCards(Position, Seat);
	return Total;
}

bool IsTeammate(int A, int B, int LandlordSeat)
{
	if(A < 0 || B < 0 || A == B)
		return false;
	return A != LandlordSeat && B != LandlordSeat;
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

void ApplySimMove(CSimPosition &Position, int Seat, const SMove &Move)
{
	if(Move.m_Pass)
	{
		ApplySimPass(Position, Seat);
		return;
	}
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		Position.m_aCounts[Seat][Rank] -= Move.m_aRemove[Rank];
	Position.m_LastPlay = Move.m_Shape;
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

void AddShapeMove(std::vector<SMove> &Moves, ECombination Combination, int MainRank, int SeqLength,
	int WingSize, const uint8_t *pRemove)
{
	SMove Move;
	Move.m_Shape.m_Combination = Combination;
	Move.m_Shape.m_MainRank = MainRank;
	Move.m_Shape.m_SequenceLength = SeqLength;
	Move.m_Shape.m_WingSize = WingSize;
	int Cards = 0;
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		Move.m_aRemove[Rank] = pRemove[Rank];
		Cards += pRemove[Rank];
	}
	Move.m_Shape.m_Cards = Cards;
	Moves.push_back(Move);
}

void EnumerateWingRanks(const int *pCounts, const bool *pBlocked, int StartRank, int Needed, int PerWing,
	std::vector<int> &Current, std::vector<std::vector<int>> &Out, int &Budget)
{
	if(static_cast<int>(Current.size()) == Needed)
	{
		Out.push_back(Current);
		Budget--;
		return;
	}
	for(int Rank = StartRank; Rank < RANK_COUNT && Budget > 0; Rank++)
	{
		if(pBlocked[Rank] || pCounts[Rank] < PerWing)
			continue;
		Current.push_back(Rank);
		EnumerateWingRanks(pCounts, pBlocked, Rank + 1, Needed, PerWing, Current, Out, Budget);
		Current.pop_back();
		if(Budget <= 0)
			return;
	}
}

void AddWingedCoreMoves(std::vector<SMove> &Moves, const int *pCounts, ECombination Combination,
	int MainRank, int CoreStart, int CoreEnd, int CoreLength, int CoreCount, int WingSize, int Needed,
	int MaxCombos)
{
	bool aBlocked[RANK_COUNT] = {};
	if(WingSize == 2)
	{
		for(int Rank = CoreStart; Rank <= CoreEnd; Rank++)
			aBlocked[Rank] = true;
	}
	std::vector<std::vector<int>> Combos;
	std::vector<int> Current;
	int Budget = MaxCombos;
	EnumerateWingRanks(pCounts, aBlocked, 0, Needed, WingSize, Current, Combos, Budget);
	for(const std::vector<int> &Wing : Combos)
	{
		uint8_t aRemove[RANK_COUNT] = {};
		for(int Rank = CoreStart; Rank <= CoreEnd; Rank++)
			aRemove[Rank] = static_cast<uint8_t>(CoreCount);
		for(int Rank : Wing)
			aRemove[Rank] = static_cast<uint8_t>(aRemove[Rank] + WingSize);
		AddShapeMove(Moves, Combination, MainRank, CoreLength == 1 ? 0 : CoreLength, WingSize, aRemove);
	}
}

void GenerateLeadMoves(const int *pCounts, std::vector<SMove> &Moves, bool WideWings)
{
	Moves.clear();
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		uint8_t aRemove[RANK_COUNT] = {};
		if(pCounts[Rank] >= 1)
		{
			aRemove[Rank] = 1;
			AddShapeMove(Moves, COMBO_SINGLE, Rank, 0, 0, aRemove);
		}
		if(pCounts[Rank] >= 2)
		{
			aRemove[Rank] = 2;
			AddShapeMove(Moves, COMBO_PAIR, Rank, 0, 0, aRemove);
		}
		if(pCounts[Rank] >= 3)
		{
			// Three matching cards are a legal trio even when the fourth
			// matching card remains in hand. Trio+single must still use a wing
			// of a different rank, generated below, because four equal cards
			// are interpreted as a bomb by EvaluatePlay.
			aRemove[Rank] = 3;
			AddShapeMove(Moves, COMBO_TRIO, Rank, 0, 0, aRemove);
		}
		if(pCounts[Rank] == 4)
		{
			aRemove[Rank] = 4;
			AddShapeMove(Moves, COMBO_BOMB, Rank, 0, 0, aRemove);
		}
	}
	if(pCounts[RANK_BLACK_JOKER] > 0 && pCounts[RANK_RED_JOKER] > 0)
	{
		uint8_t aRemove[RANK_COUNT] = {};
		aRemove[RANK_BLACK_JOKER] = 1;
		aRemove[RANK_RED_JOKER] = 1;
		AddShapeMove(Moves, COMBO_ROCKET, RANK_RED_JOKER, 0, 0, aRemove);
	}
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		if(pCounts[Rank] < 3)
			continue;
		for(int Wing = 0; Wing < RANK_COUNT; Wing++)
		{
			if(Wing == Rank)
				continue;
			if(pCounts[Wing] >= 1)
			{
				uint8_t aRemove[RANK_COUNT] = {};
				aRemove[Rank] = 3;
				aRemove[Wing] = 1;
				AddShapeMove(Moves, COMBO_TRIO_SINGLE, Rank, 0, 1, aRemove);
			}
			if(pCounts[Wing] >= 2)
			{
				uint8_t aRemove[RANK_COUNT] = {};
				aRemove[Rank] = 3;
				aRemove[Wing] = 2;
				AddShapeMove(Moves, COMBO_TRIO_PAIR, Rank, 0, 2, aRemove);
			}
		}
	}
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		if(pCounts[Rank] != 4)
			continue;
		// Four with two singles must use two distinct ranks, matching
		// EvaluatePlay's left-over check. A pair cannot serve as two singles.
		for(int First = 0; First < RANK_COUNT; First++)
		{
			if(First == Rank || pCounts[First] < 1)
				continue;
			for(int Second = First + 1; Second < RANK_COUNT; Second++)
			{
				if(Second == Rank || pCounts[Second] < 1)
					continue;
				uint8_t aRemove[RANK_COUNT] = {};
				aRemove[Rank] = 4;
				aRemove[First] += 1;
				aRemove[Second] += 1;
				AddShapeMove(Moves, COMBO_FOUR_TWO_SINGLES, Rank, 0, 1, aRemove);
			}
		}
		for(int First = 0; First < RANK_COUNT; First++)
		{
			if(First == Rank || pCounts[First] < 2)
				continue;
			for(int Second = First + 1; Second < RANK_COUNT; Second++)
			{
				if(Second == Rank || pCounts[Second] < 2)
					continue;
				uint8_t aRemove[RANK_COUNT] = {};
				aRemove[Rank] = 4;
				aRemove[First] += 2;
				aRemove[Second] += 2;
				AddShapeMove(Moves, COMBO_FOUR_TWO_PAIRS, Rank, 0, 2, aRemove);
			}
		}
	}
	for(int Start = 0; Start <= SEQUENCE_TOP_RANK; Start++)
	{
		for(int Length = MIN_STRAIGHT; Start + Length - 1 <= SEQUENCE_TOP_RANK; Length++)
		{
			bool Usable = true;
			for(int Rank = Start; Rank < Start + Length; Rank++)
			{
				if(pCounts[Rank] < 1)
				{
					Usable = false;
					break;
				}
			}
			if(!Usable)
				break;
			uint8_t aRemove[RANK_COUNT] = {};
			for(int Rank = Start; Rank < Start + Length; Rank++)
				aRemove[Rank] = 1;
			AddShapeMove(Moves, COMBO_STRAIGHT, Start + Length - 1, Length, 0, aRemove);
		}
	}
	for(int Start = 0; Start <= SEQUENCE_TOP_RANK; Start++)
	{
		for(int Length = MIN_PAIR_STRAIGHT; Start + Length - 1 <= SEQUENCE_TOP_RANK; Length++)
		{
			bool Usable = true;
			for(int Rank = Start; Rank < Start + Length; Rank++)
			{
				if(pCounts[Rank] < 2)
				{
					Usable = false;
					break;
				}
			}
			if(!Usable)
				break;
			uint8_t aRemove[RANK_COUNT] = {};
			for(int Rank = Start; Rank < Start + Length; Rank++)
				aRemove[Rank] = 2;
			AddShapeMove(Moves, COMBO_PAIR_STRAIGHT, Start + Length - 1, Length, 2, aRemove);
		}
	}
	for(int Start = 0; Start <= SEQUENCE_TOP_RANK; Start++)
	{
		for(int Length = MIN_AIRPLANE; Start + Length - 1 <= SEQUENCE_TOP_RANK; Length++)
		{
			bool Usable = true;
			for(int Rank = Start; Rank < Start + Length; Rank++)
			{
				if(pCounts[Rank] < 3)
				{
					Usable = false;
					break;
				}
			}
			if(!Usable)
				break;
			const int MainRank = Start + Length - 1;
			uint8_t aCore[RANK_COUNT] = {};
			for(int Rank = Start; Rank <= MainRank; Rank++)
				aCore[Rank] = 3;
			AddShapeMove(Moves, COMBO_AIRPLANE, MainRank, Length, 0, aCore);
			const int MaxCombos = WideWings ? 4096 : MAX_POLICY_WING_COMBOS;
			AddWingedCoreMoves(Moves, pCounts, COMBO_AIRPLANE_SINGLE, MainRank, Start, MainRank, Length, 3,
				1, Length, MaxCombos);
			AddWingedCoreMoves(Moves, pCounts, COMBO_AIRPLANE_PAIR, MainRank, Start, MainRank, Length, 3,
				2, Length, MaxCombos);
		}
	}
}

void GenerateMoves(const CSimPosition &Position, int Seat, std::vector<SMove> &Moves, bool WideWings = false)
{
	Moves.clear();
	const int *pCounts = Position.m_aCounts[Seat];
	if(Position.m_RoundOpen)
	{
		GenerateLeadMoves(pCounts, Moves, WideWings);
		return;
	}
	std::vector<SMove> All;
	GenerateLeadMoves(pCounts, All, WideWings);
	Moves.reserve(All.size());
	for(const SMove &Move : All)
	{
		if(CanFollowShape(Move.m_Shape, Position.m_LastPlay))
			Moves.push_back(Move);
	}
}

// Complete exact endgame solver for small sampled worlds. All farmers share the
// same minimizer utility, so the game is a two-team zero-sum minimax.
struct SExactKey
{
	std::array<std::array<uint8_t, RANK_COUNT>, MAX_SEATS> m_aCounts{};
	int8_t m_LastPlayMain = -1;
	uint8_t m_LastPlayCombo = COMBO_INVALID;
	uint8_t m_LastPlaySeq = 0;
	uint8_t m_LastPlayWing = 0;
	uint8_t m_LastPlayCards = 0;
	int8_t m_LastPlaySeat = -1;
	int8_t m_CurrentSeat = -1;
	int8_t m_LandlordSeat = -1;
	uint8_t m_RoundOpen = 0;
	uint8_t m_ConsecutivePasses = 0;

	bool operator==(const SExactKey &Other) const
	{
		return m_aCounts == Other.m_aCounts &&
			m_LastPlayMain == Other.m_LastPlayMain &&
			m_LastPlayCombo == Other.m_LastPlayCombo &&
			m_LastPlaySeq == Other.m_LastPlaySeq &&
			m_LastPlayWing == Other.m_LastPlayWing &&
			m_LastPlayCards == Other.m_LastPlayCards &&
			m_LastPlaySeat == Other.m_LastPlaySeat &&
			m_CurrentSeat == Other.m_CurrentSeat &&
			m_LandlordSeat == Other.m_LandlordSeat &&
			m_RoundOpen == Other.m_RoundOpen &&
			m_ConsecutivePasses == Other.m_ConsecutivePasses;
	}
};

uint64_t HashKey(const SExactKey &Key)
{
	uint64_t Hash = 1469598103934665603ULL;
	auto Mix = [&Hash](uint64_t Value) {
		Hash ^= Value;
		Hash *= 1099511628211ULL;
	};
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			Mix(Key.m_aCounts[Seat][Rank]);
	Mix(static_cast<uint8_t>(Key.m_LastPlayMain));
	Mix(Key.m_LastPlayCombo);
	Mix(Key.m_LastPlaySeq);
	Mix(Key.m_LastPlayWing);
	Mix(Key.m_LastPlayCards);
	Mix(static_cast<uint8_t>(Key.m_LastPlaySeat));
	Mix(static_cast<uint8_t>(Key.m_CurrentSeat));
	Mix(static_cast<uint8_t>(Key.m_LandlordSeat));
	Mix(Key.m_RoundOpen);
	Mix(Key.m_ConsecutivePasses);
	return Hash;
}

struct SExactEntry
{
	SExactKey m_Key{};
	int8_t m_Result = 0;
	uint8_t m_Valid = 0;
};

class CExactSolver
{
public:
	CExactSolver(int &Nodes, int Budget, size_t TableSize = EXACT_TABLE_SIZE) :
		m_Nodes(Nodes), m_Budget(Budget), m_TableSize(TableSize), m_TableMask(TableSize - 1)
	{
	}
	int Solve(const CSimPosition &Position, int NodeLimit, int MaxCards = EXACT_CARDS_LIMIT)
	{
		if(TotalCards(Position) > MaxCards)
			return UNKNOWN;
		m_Limit = std::min(m_Budget, NodeLimit);
		if(m_Nodes >= m_Limit)
			return UNKNOWN;
		if(m_Table.empty())
			m_Table.resize(m_TableSize);
		return SolveNode(Position);
	}

private:
	int &m_Nodes;
	int m_Budget;
	size_t m_TableSize = EXACT_TABLE_SIZE;
	size_t m_TableMask = EXACT_TABLE_SIZE - 1;
	int m_Limit = 0;
	std::vector<SExactEntry> m_Table;

	SExactKey MakeKey(const CSimPosition &Position) const
	{
		SExactKey Key{};
		for(int Seat = 0; Seat < Position.m_SeatCount; Seat++)
			for(int Rank = 0; Rank < RANK_COUNT; Rank++)
				Key.m_aCounts[Seat][Rank] = static_cast<uint8_t>(Position.m_aCounts[Seat][Rank]);
		Key.m_LastPlayMain = static_cast<int8_t>(Position.m_LastPlay.m_MainRank);
		Key.m_LastPlayCombo = static_cast<uint8_t>(Position.m_LastPlay.m_Combination);
		Key.m_LastPlaySeq = static_cast<uint8_t>(Position.m_LastPlay.m_SequenceLength);
		Key.m_LastPlayWing = static_cast<uint8_t>(Position.m_LastPlay.m_WingSize);
		Key.m_LastPlayCards = static_cast<uint8_t>(Position.m_LastPlay.m_Cards);
		Key.m_LastPlaySeat = static_cast<int8_t>(Position.m_LastPlaySeat);
		Key.m_CurrentSeat = static_cast<int8_t>(Position.m_CurrentSeat);
		Key.m_LandlordSeat = static_cast<int8_t>(Position.m_LandlordSeat);
		Key.m_RoundOpen = Position.m_RoundOpen ? 1 : 0;
		Key.m_ConsecutivePasses = static_cast<uint8_t>(Position.m_ConsecutivePasses);
		return Key;
	}

	int SolveNode(const CSimPosition &Position)
	{
		if(Position.m_WinnerSeat >= 0)
			return Position.m_WinnerSeat == Position.m_LandlordSeat ? 1 : -1;
		if(m_Nodes >= m_Limit)
			return UNKNOWN;
		const SExactKey Key = MakeKey(Position);
		const uint64_t Hash = HashKey(Key);
		size_t Slot = static_cast<size_t>(Hash) & m_TableMask;
		for(int Probe = 0; Probe < 128; Probe++)
		{
			const SExactEntry &Entry = m_Table[Slot];
			if(!Entry.m_Valid)
				break;
			if(Entry.m_Key == Key)
				return Entry.m_Result;
			Slot = (Slot + 1) & m_TableMask;
		}
		m_Nodes++;

		const int Seat = Position.m_CurrentSeat;
		const bool LandlordTurn = Seat == Position.m_LandlordSeat;
		std::vector<SMove> Moves;
		GenerateMoves(Position, Seat, Moves, true);
		if(!Position.m_RoundOpen)
		{
			SMove Pass;
			Pass.m_Pass = true;
			Moves.push_back(Pass);
		}
		if(Moves.empty())
			return UNKNOWN;
		const int CurrentCards = HandCards(Position, Seat);
		std::sort(Moves.begin(), Moves.end(), [&](const SMove &Left, const SMove &Right) {
			const bool LeftWin = !Left.m_Pass && Left.m_Shape.m_Cards == CurrentCards;
			const bool RightWin = !Right.m_Pass && Right.m_Shape.m_Cards == CurrentCards;
			if(LeftWin != RightWin)
				return LeftWin;
			const bool LeftBomb = !Left.m_Pass &&
				(Left.m_Shape.m_Combination == COMBO_BOMB || Left.m_Shape.m_Combination == COMBO_ROCKET);
			const bool RightBomb = !Right.m_Pass &&
				(Right.m_Shape.m_Combination == COMBO_BOMB || Right.m_Shape.m_Combination == COMBO_ROCKET);
			if(LeftBomb != RightBomb)
				return !LeftBomb;
			if(Left.m_Shape.m_Cards != Right.m_Shape.m_Cards)
				return Left.m_Shape.m_Cards > Right.m_Shape.m_Cards;
			return Left.m_Pass < Right.m_Pass;
		});

		int Result = UNKNOWN;
		if(LandlordTurn)
		{
			bool AllFalse = true;
			for(const SMove &Move : Moves)
			{
				CSimPosition Child = Position;
				ApplySimMove(Child, Seat, Move);
				const int Value = SolveNode(Child);
				if(Value == UNKNOWN)
				{
					AllFalse = false;
					Result = UNKNOWN;
					break;
				}
				if(Value == 1)
				{
					Result = 1;
					AllFalse = false;
					break;
				}
			}
			if(Result == UNKNOWN && AllFalse)
				Result = -1;
		}
		else
		{
			bool AllTrue = true;
			for(const SMove &Move : Moves)
			{
				CSimPosition Child = Position;
				ApplySimMove(Child, Seat, Move);
				const int Value = SolveNode(Child);
				if(Value == UNKNOWN)
				{
					AllTrue = false;
					Result = UNKNOWN;
					break;
				}
				if(Value == -1)
				{
					Result = -1;
					AllTrue = false;
					break;
				}
			}
			if(Result == UNKNOWN && AllTrue)
				Result = 1;
		}
		if(Result != UNKNOWN)
		{
			Slot = static_cast<size_t>(Hash) & m_TableMask;
			for(int Probe = 0; Probe < 128; Probe++)
			{
				SExactEntry &Entry = m_Table[Slot];
				if(!Entry.m_Valid)
				{
					Entry.m_Key = Key;
					Entry.m_Result = static_cast<int8_t>(Result);
					Entry.m_Valid = 1;
					break;
				}
				if(Entry.m_Key == Key)
				{
					Entry.m_Result = static_cast<int8_t>(Result);
					break;
				}
				Slot = (Slot + 1) & m_TableMask;
			}
		}
		return Result;
	}
};

struct CRolloutResult
{
	double m_Value = 0.0;
	int m_Depth = 0;
	bool m_BudgetHit = false;
};

double ExplainTruncation(const CSimPosition &Position, bool Expert);

// Weighted average of one root candidate over sampled worlds.
struct CCandidateValue
{
	double m_Sum = 0.0;
	double m_WeightSum = 0.0;
	int m_Count = 0;
	// Weighted mean; missing coverage is never treated as a measured zero.
	double Mean() const { return m_Count > 0 && m_WeightSum > 0.0 ? m_Sum / m_WeightSum : -1e9; }
};
double ExplainTruncation(const CSimPosition &Position, bool Expert)
{
	if(Position.m_LandlordSeat < 0)
		return 0.0;
	if(Position.m_WinnerSeat >= 0)
		return Position.m_WinnerSeat == Position.m_LandlordSeat ? 1.0 : -1.0;

	const int LandlordSeat = Position.m_LandlordSeat;
	const int LandlordPlays = EstimatePlays(Position.m_aCounts[LandlordSeat]);
	int FarmerMinPlays = 99;
	int FarmerMinCards = 0;
	int FarmerTotalCards = 0;
	double FarmerControl = 0.0;
	for(int Seat = 0; Seat < Position.m_SeatCount; Seat++)
	{
		if(Seat == LandlordSeat)
			continue;
		const int Plays = EstimatePlays(Position.m_aCounts[Seat]);
		if(Plays < FarmerMinPlays)
		{
			FarmerMinPlays = Plays;
			FarmerMinCards = HandCards(Position, Seat);
		}
		FarmerTotalCards += HandCards(Position, Seat);
		FarmerControl += HandControl(Position.m_aCounts[Seat]);
	}
	const double LandlordControl = HandControl(Position.m_aCounts[LandlordSeat]);
	double Value = static_cast<double>(FarmerMinPlays - LandlordPlays) / 5.0;
	if(Expert)
	{
		Value += 0.16 * (LandlordControl - FarmerControl);
		if(Position.m_LastPlaySeat >= 0)
		{
			const bool LeaderIsLandlord = Position.m_LastPlaySeat == LandlordSeat;
			Value += LeaderIsLandlord ? 0.12 : -0.12;
		}
		if(FarmerMinCards > 0 && FarmerMinCards <= 2)
			Value -= 0.18;
		if(LandlordPlays <= 1)
			Value += 0.15;
		Value -= 0.012 * static_cast<double>(FarmerTotalCards);
	}
	else
	{
		if(FarmerMinCards > 0 && FarmerMinCards <= 2)
			Value -= 0.12;
	}
	return std::max(-0.99, std::min(0.99, Value));
}

double QualityOfCounts(const int *pCounts)
{
	if(TotalFromCounts(pCounts) == 0)
		return 100.0;
	return -2.1 * static_cast<double>(EstimatePlays(pCounts)) -
		0.08 * static_cast<double>(TotalFromCounts(pCounts)) -
		0.22 * HandControl(pCounts);
}

double MoveStructurePenalty(const int *pBefore, const int *pAfter, const SMove &Move, bool UrgentOpponent,
	bool MateWinning)
{
	if(Move.m_Pass)
		return 0.0;
	double Penalty = 0.0;
	const bool Bomb = Move.m_Shape.m_Combination == COMBO_BOMB;
	const bool Rocket = Move.m_Shape.m_Combination == COMBO_ROCKET;
	if(Bomb || Rocket)
	{
		if(!UrgentOpponent && !MateWinning && Move.m_Shape.m_Cards < TotalFromCounts(pBefore) &&
			TotalFromCounts(pAfter) > 1)
			Penalty -= Bomb ? 4.8 : 5.5;
	}
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		const int Before = pBefore[Rank];
		const int After = pAfter[Rank];
		if(Before == 4 && After > 0)
			Penalty -= 2.4;
		else if(Before == 3 && After == 2)
			Penalty -= 0.7;
		else if(Before == 3 && After == 1)
			Penalty -= 1.2;
		else if(Before == 2 && After == 1)
			Penalty -= 0.35;
		if(Before == 2 && After == 0 && Move.m_Shape.m_Combination == COMBO_SINGLE)
			Penalty -= 0.5;
	}
	if(pBefore[RANK_BLACK_JOKER] > 0 && pBefore[RANK_RED_JOKER] > 0)
	{
		if((pAfter[RANK_BLACK_JOKER] == 0) != (pAfter[RANK_RED_JOKER] == 0))
			Penalty -= 3.5;
	}
	return Penalty;
}

SMove SelectPolicyMove(CSimPosition &Position, int Seat, CExpertPrng &Rng, double Noise, bool Expert)
{
	std::vector<SMove> Moves;
	GenerateMoves(Position, Seat, Moves, false);
	std::vector<SMove> Options;
	Options.reserve(Moves.size() + 1);
	for(const SMove &Move : Moves)
		Options.push_back(Move);
	const bool RoundOpen = Position.m_RoundOpen;
	if(!RoundOpen)
	{
		SMove Pass;
		Pass.m_Pass = true;
		Options.push_back(Pass);
	}
	const int *pCurrent = Position.m_aCounts[Seat];
	const int CurrentCards = HandCards(Position, Seat);
	const int LandlordSeat = Position.m_LandlordSeat;

	int AnyOpponentMin = 99;
	int MateCards = 99;
	for(int Other = 0; Other < Position.m_SeatCount; Other++)
	{
		if(Other == Seat)
			continue;
		const int Cards = HandCards(Position, Other);
		if(IsTeammate(Other, Seat, LandlordSeat))
			MateCards = std::min(MateCards, Cards);
		else
			AnyOpponentMin = std::min(AnyOpponentMin, Cards);
	}
	const bool OpponentUrgent = AnyOpponentMin <= 2;
	const bool OpponentOne = AnyOpponentMin == 1;
	const bool MateLeads = !RoundOpen && Position.m_LastPlaySeat >= 0 &&
		IsTeammate(Position.m_LastPlaySeat, Seat, LandlordSeat);
	const bool MateWinning = MateLeads && (MateCards <= 5);

	double BestScore = -1e18;
	const SMove *pBest = nullptr;
	for(const SMove &Move : Options)
	{
		int aAfter[RANK_COUNT];
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			aAfter[Rank] = pCurrent[Rank] - Move.m_aRemove[Rank];
		if(Move.m_Pass)
		{
			double Score = QualityOfCounts(pCurrent);
			Score += RoundOpen ? -100.0 : 0.0;
			Score -= OpponentUrgent ? 4.5 : 0.85;
			if(MateLeads)
				Score += MateWinning ? 3.5 : 1.1;
			if(MateCards <= 2)
				Score += 2.0;
			if(Noise > 0.0)
				Score += Noise * (Rng.Unit() - 0.5) * 0.9;
			if(Score > BestScore)
			{
				BestScore = Score;
				pBest = &Move;
			}
			continue;
		}
		const bool WinsNow = Move.m_Shape.m_Cards == CurrentCards;
		double Score = QualityOfCounts(aAfter);
		if(WinsNow)
			Score += 100.0;
		else
		{
			Score += 0.75; // Tempo: making a play gains the lead if uncontested.
			Score += MoveStructurePenalty(pCurrent, aAfter, Move, OpponentUrgent, MateWinning);
			if(MateLeads && MateWinning && !WinsNow)
				Score -= 2.6;
			if(MateLeads && !MateWinning && !WinsNow)
				Score -= 0.35;
			if(OpponentUrgent)
				Score += 1.8;
			if(OpponentOne && Move.m_Shape.m_Combination == COMBO_SINGLE &&
				Move.m_Shape.m_MainRank < RANK_TWO)
				Score -= 2.2;
			if(Expert && RoundOpen && MateCards <= 2 && Move.m_Shape.m_Combination != COMBO_SINGLE &&
				Move.m_Shape.m_Combination != COMBO_PAIR && Move.m_Shape.m_Cards < TotalFromCounts(pCurrent))
				Score -= 0.25;
		}
		Score -= 0.025 * Move.m_Shape.m_MainRank;
		if(Noise > 0.0)
			Score += Noise * (Rng.Unit() - 0.5) * 1.2;
		if(Score > BestScore)
		{
			BestScore = Score;
			pBest = &Move;
		}
	}
	if(pBest == nullptr)
	{
		SMove Pass;
		Pass.m_Pass = true;
		return Pass;
	}
	SMove Chosen = *pBest;
	ApplySimMove(Position, Seat, Chosen);
	return Chosen;
}

CRolloutResult RunExpertRollout(CSimPosition Position, CExpertPrng &Rng, int OurSeat, int MaxDepth,
	double Noise, int NodeBudget, int &Nodes, CExactSolver *pSolver, uint64_t CommonSeed = 0)
{
	CRolloutResult Result;
	int Depth = 0;
	while(Position.m_WinnerSeat < 0 && Depth < MaxDepth)
	{
		if(pSolver != nullptr && TotalCards(Position) <= EXACT_CARDS_LIMIT)
		{
			const int Exact = pSolver->Solve(Position, NodeBudget);
			if(Exact != UNKNOWN)
			{
				Result.m_Value = OurSeat == Position.m_LandlordSeat ? static_cast<double>(Exact) : -static_cast<double>(Exact);
				Result.m_Depth = Depth;
				Result.m_BudgetHit = false;
				return Result;
			}
		}
		if(Nodes >= NodeBudget)
		{
			Result.m_BudgetHit = true;
			break;
		}
		const int Seat = Position.m_CurrentSeat;
		if(Noise > 0.0 && CommonSeed != 0)
		{
			// Common random numbers: every root candidate evaluated in the
			// same (world, playout) stream sees the same policy perturbation at
			// the same ply and seat, so candidate differences are not inflated
			// by unrelated RNG draws.
			CExpertPrng PlyRng(MixSeed(CommonSeed,
				static_cast<uint64_t>(Depth) * 131 + static_cast<uint64_t>(Seat) * 17 + 1));
			SelectPolicyMove(Position, Seat, PlyRng, Noise, true);
		}
		else
		{
			SelectPolicyMove(Position, Seat, Rng, Noise, true);
		}
		Nodes++;
		Depth++;
	}
	double Value = ExplainTruncation(Position, true);
	if(OurSeat != Position.m_LandlordSeat)
		Value = -Value;
	Result.m_Value = Value;
	Result.m_Depth = Depth;
	return Result;
}

struct CWorld
{
	int m_aCounts[MAX_SEATS][RANK_COUNT] = {};
	double m_Weight = 1.0;
};

double WorldWeight(const CWorld &World)
{
	return World.m_Weight > 0.0 ? World.m_Weight : 1e-6;
}

bool IsSeatPublic(const CBotObservation &Observation, int Seat)
{
	return Seat != Observation.m_Seat && Seat >= 0 && Seat < Observation.m_SeatCount &&
		Observation.m_aRevealed[Seat] && !Observation.m_aPublicHands[Seat].empty() &&
		static_cast<int>(Observation.m_aPublicHands[Seat].size()) == Observation.m_aHandCounts[Seat];
}

// Builds the unseen card pool for a sampled world. Revealed opponents are
// removed from the pool and copied verbatim into every world; their hand count
// is therefore never added to the sample total. An unrevealed landlord keeps
// any still-unplayed public bottom cards pinned to its own seat.
bool BuildUnseenPoolExpert(const CBotObservation &Observation, CCardList &Pool)
{
	CCardList Remaining = StandardDeck();
	auto RemoveExact = [&Remaining](const CCard &Card) {
		auto It = std::find(Remaining.begin(), Remaining.end(), Card);
		if(It != Remaining.end())
		{
			Remaining.erase(It);
			return true;
		}
		return false;
	};
	for(const CCard &Card : Observation.m_Hand)
		RemoveExact(Card);
	for(const CActionRecord &Record : Observation.m_aHistory)
	{
		if(Record.m_Type != EActionType::PLAY)
			continue;
		for(const CCard &Card : Record.m_Cards)
			RemoveExact(Card);
	}
	int OthersTotal = 0;
	for(int Seat = 0; Seat < Observation.m_SeatCount; Seat++)
	{
		if(Seat == Observation.m_Seat)
			continue;
		if(Observation.m_aHandCounts[Seat] < 0)
			return false;
		int SampleCount = Observation.m_aHandCounts[Seat];
		if(IsSeatPublic(Observation, Seat))
		{
			// A revealed seat's entire hand is already removed from the pool
			// below and is copied verbatim into every world. It must not be
			// sampled a second time from the remaining cards.
			for(const CCard &Card : Observation.m_aPublicHands[Seat])
				RemoveExact(Card);
			SampleCount = 0;
		}
		else if(Seat == Observation.m_LandlordSeat && Observation.m_BottomPublic)
		{
			// Bottom cards are public facts and belong to the landlord. Pin any
			// still-unplayed bottom card to the landlord instead of sampling it
			// into a farmer hand.
			for(const CCard &Card : Observation.m_BottomCards)
			{
				if(RemoveExact(Card))
					SampleCount--;
			}
			if(SampleCount < 0)
				return false;
		}
		OthersTotal += SampleCount;
	}
	if(static_cast<int>(Remaining.size()) != OthersTotal)
		return false;
	Pool = Remaining;
	return true;
}

bool AssignWorldExpert(const CBotObservation &Observation, const CCardList &Pool, CExpertPrng &Rng, CWorld &World)
{
	CCardList Shuffled = Pool;
	ShuffleAny(Shuffled, Rng);
	size_t Index = 0;
	for(int Offset = 1; Offset < Observation.m_SeatCount; Offset++)
	{
		const int Seat = (Observation.m_Seat + Offset) % Observation.m_SeatCount;
		if(IsSeatPublic(Observation, Seat))
		{
			for(int Rank = 0; Rank < RANK_COUNT; Rank++)
				World.m_aCounts[Seat][Rank] = 0;
			for(const CCard &Card : Observation.m_aPublicHands[Seat])
				World.m_aCounts[Seat][Card.m_Rank]++;
			continue;
		}
		int Count = Observation.m_aHandCounts[Seat];
		if(Count < 0)
			return false;
		if(Seat == Observation.m_LandlordSeat && Observation.m_BottomPublic)
		{
			for(int Rank = 0; Rank < RANK_COUNT; Rank++)
				World.m_aCounts[Seat][Rank] = 0;
			for(const CCard &Card : Observation.m_BottomCards)
			{
				bool Played = false;
				for(const CActionRecord &Record : Observation.m_aHistory)
				{
					if(Record.m_Type != EActionType::PLAY)
						continue;
					if(std::find(Record.m_Cards.begin(), Record.m_Cards.end(), Card) != Record.m_Cards.end())
					{
						Played = true;
						break;
					}
				}
				if(Played)
					continue;
				World.m_aCounts[Seat][Card.m_Rank]++;
				Count--;
			}
		}
		else
		{
			for(int Rank = 0; Rank < RANK_COUNT; Rank++)
				World.m_aCounts[Seat][Rank] = 0;
		}
		if(Count < 0 || Index + static_cast<size_t>(Count) > Shuffled.size())
			return false;
		for(int Card = 0; Card < Count; Card++)
			World.m_aCounts[Seat][Shuffled[Index + Card].m_Rank]++;
		Index += static_cast<size_t>(Count);
	}
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		World.m_aCounts[Observation.m_Seat][Rank] = 0;
	for(const CCard &Card : Observation.m_Hand)
		World.m_aCounts[Observation.m_Seat][Card.m_Rank]++;
	return Index == Shuffled.size();
}

struct CHistoryContext
{
	std::vector<CPlayShape> m_aPrevious;
	std::vector<char> m_aLeading;
};

void ComputeHistoryContextExpert(const std::vector<CActionRecord> &History, int SeatCount,
	CHistoryContext &Out)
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

bool HasOrdinaryResponseShape(const int *pCounts, const CPlayShape &Previous)
{
	if(!Previous.IsValid())
		return false;
	const ECombination Combo = Previous.m_Combination;
	if(Combo == COMBO_ROCKET || Combo == COMBO_BOMB)
		return false;
	const int Main = Previous.m_MainRank;
	const int SeqLen = Previous.m_SequenceLength;
	switch(Combo)
	{
	case COMBO_SINGLE:
		for(int Rank = Main + 1; Rank < RANK_COUNT; Rank++)
			if(pCounts[Rank] >= 1)
				return true;
		return false;
	case COMBO_PAIR:
		for(int Rank = Main + 1; Rank < RANK_COUNT; Rank++)
			if(pCounts[Rank] >= 2)
				return true;
		return false;
	case COMBO_TRIO:
		for(int Rank = Main + 1; Rank < RANK_COUNT; Rank++)
			if(pCounts[Rank] >= 3)
				return true;
		return false;
	case COMBO_TRIO_SINGLE:
		for(int Rank = Main + 1; Rank < RANK_COUNT; Rank++)
		{
			if(pCounts[Rank] < 3)
				continue;
			for(int Wing = 0; Wing < RANK_COUNT; Wing++)
				if(Wing != Rank && pCounts[Wing] >= 1)
					return true;
		}
		return false;
	case COMBO_TRIO_PAIR:
		for(int Rank = Main + 1; Rank < RANK_COUNT; Rank++)
		{
			if(pCounts[Rank] < 3)
				continue;
			for(int Wing = 0; Wing < RANK_COUNT; Wing++)
				if(Wing != Rank && pCounts[Wing] >= 2)
					return true;
		}
		return false;
	case COMBO_FOUR_TWO_SINGLES:
		for(int Rank = Main + 1; Rank < RANK_COUNT; Rank++)
		{
			if(pCounts[Rank] != 4)
				continue;
			int Wings = 0;
			for(int Wing = 0; Wing < RANK_COUNT; Wing++)
				if(Wing != Rank && pCounts[Wing] >= 1)
					Wings++;
			if(Wings >= 2)
				return true;
		}
		return false;
	case COMBO_FOUR_TWO_PAIRS:
		for(int Rank = Main + 1; Rank < RANK_COUNT; Rank++)
		{
			if(pCounts[Rank] != 4)
				continue;
			int Wings = 0;
			for(int Wing = 0; Wing < RANK_COUNT; Wing++)
				if(Wing != Rank && pCounts[Wing] >= 2)
					Wings++;
			if(Wings >= 2)
				return true;
		}
		return false;
	case COMBO_STRAIGHT:
	case COMBO_PAIR_STRAIGHT:
	case COMBO_AIRPLANE:
	case COMBO_AIRPLANE_SINGLE:
	case COMBO_AIRPLANE_PAIR:
	{
		if(SeqLen <= 0)
			return false;
		const int CoreNeed = Combo == COMBO_STRAIGHT ? 1 : (Combo == COMBO_PAIR_STRAIGHT ? 2 : 3);
		for(int End = std::max(Main + 1, SeqLen - 1); End <= SEQUENCE_TOP_RANK; End++)
		{
			const int Start = End - SeqLen + 1;
			bool Ok = true;
			for(int Rank = Start; Rank <= End; Rank++)
			{
				if(pCounts[Rank] < CoreNeed)
				{
					Ok = false;
					break;
				}
			}
			if(!Ok)
				continue;
			if(Combo == COMBO_AIRPLANE_SINGLE)
			{
				int Wings = 0;
				for(int Rank = 0; Rank < RANK_COUNT; Rank++)
				{
					const int Rem = pCounts[Rank] - (Rank >= Start && Rank <= End ? 3 : 0);
					if(Rem >= 1)
						Wings++;
				}
				if(Wings < SeqLen)
					continue;
			}
			else if(Combo == COMBO_AIRPLANE_PAIR)
			{
				int Wings = 0;
				for(int Rank = 0; Rank < RANK_COUNT; Rank++)
				{
					if(Rank >= Start && Rank <= End)
						continue;
					if(pCounts[Rank] >= 2)
						Wings++;
				}
				if(Wings < SeqLen)
					continue;
			}
			return true;
		}
		return false;
	}
	default:
		return false;
	}
}

bool WorldMatchesHistoryStrict(const CBotObservation &Observation, const CWorld &World, int &PassContradictions)
{
	PassContradictions = 0;
	if(Observation.m_aHistory.empty())
		return true;
	CHistoryContext Context;
	ComputeHistoryContextExpert(Observation.m_aHistory, Observation.m_SeatCount, Context);
	int aCounts[MAX_SEATS][RANK_COUNT];
	for(int Seat = 0; Seat < Observation.m_SeatCount; Seat++)
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			aCounts[Seat][Rank] = World.m_aCounts[Seat][Rank];
	for(size_t Reverse = Observation.m_aHistory.size(); Reverse > 0; Reverse--)
	{
		const size_t Index = Reverse - 1;
		const CActionRecord &Record = Observation.m_aHistory[Index];
		if(Record.m_Seat < 0 || Record.m_Seat >= Observation.m_SeatCount)
			continue;
		if(Record.m_Type == EActionType::PLAY)
		{
			for(const CCard &Card : Record.m_Cards)
				aCounts[Record.m_Seat][Card.m_Rank]++;
			continue;
		}
		if(Record.m_Type != EActionType::PASS)
			continue;
		if(Context.m_aLeading[Index])
			return false;
		if(HasOrdinaryResponseShape(aCounts[Record.m_Seat], Context.m_aPrevious[Index]))
			PassContradictions++;
	}
	return true;
}

// Soft Bayesian compatibility with public bidding, robbing, revealing and
// doubling actions. It never hard-rejects a world: in a real table a human may
// bid or double for reasons outside this heuristic, so these act as prior
// weights only.
double WorldActionLikelihood(const CBotObservation &Observation, const CWorld &World,
	int aInitial[MAX_SEATS][RANK_COUNT])
{
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			aInitial[Seat][Rank] = Seat < Observation.m_SeatCount ? World.m_aCounts[Seat][Rank] : 0;
	for(const CActionRecord &Record : Observation.m_aHistory)
	{
		if(Record.m_Type == EActionType::PLAY && Record.m_Seat >= 0 && Record.m_Seat < Observation.m_SeatCount)
		{
			for(const CCard &Card : Record.m_Cards)
				aInitial[Record.m_Seat][Card.m_Rank]++;
		}
	}
	// The landlord received the bottom three cards after bidding/robbing; strip
	// them to recover the 17-card hand that was bid with.
	if(Observation.m_LandlordSeat >= 0 && Observation.m_LandlordSeat < Observation.m_SeatCount &&
		Observation.m_BottomPublic)
	{
		for(const CCard &Card : Observation.m_BottomCards)
			aInitial[Observation.m_LandlordSeat][Card.m_Rank] =
				std::max(0, aInitial[Observation.m_LandlordSeat][Card.m_Rank] - 1);
	}
	double Weight = 1.0;
	int HighestBid = 0;
	for(const CActionRecord &Record : Observation.m_aHistory)
	{
		if(Record.m_Seat < 0 || Record.m_Seat >= Observation.m_SeatCount || Record.m_Seat == Observation.m_Seat)
			continue;
		const int *pHand = aInitial[Record.m_Seat];
		const int Strength = HandStrengthFromCounts(pHand);
		if(Record.m_Type == EActionType::BID)
		{
			int Desired = 0;
			if(Strength >= 28)
				Desired = 3;
			else if(Strength >= 22)
				Desired = 2;
			else if(Strength >= 16)
				Desired = 1;
			const int Expected = Desired > HighestBid ? Desired : 0;
			Weight *= Expected == Record.m_Value ? 1.0 : 0.45;
		}
		else if(Record.m_Type == EActionType::ROB || Record.m_Type == EActionType::DECLINE_ROB)
		{
			const bool Expected = Observation.m_RobEnabled && Strength >= 26;
			const bool Observed = Record.m_Type == EActionType::ROB;
			Weight *= Expected == Observed ? 1.0 : 0.4;
		}
		else if(Record.m_Type == EActionType::REVEAL)
		{
			const bool Possible = Strength >= 30;
			Weight *= Possible ? 1.15 : 0.25;
		}
		else if(Record.m_Type == EActionType::DOUBLE)
		{
			if(Record.m_Seat != Observation.m_LandlordSeat)
				Weight *= Strength >= 24 ? 1.15 : 0.25;
		}
		if(Record.m_Type == EActionType::BID)
			HighestBid = std::max(HighestBid, Record.m_Value);
	}
	return Weight;
}

CSimPosition MakeSimPositionExpert(const CBotObservation &Observation, const CWorld &World)
{
	CSimPosition Position;
	Position.m_SeatCount = Observation.m_SeatCount;
	for(int Seat = 0; Seat < Observation.m_SeatCount; Seat++)
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			Position.m_aCounts[Seat][Rank] = World.m_aCounts[Seat][Rank];
	Position.m_LastPlay = ShapeOf(Observation.m_LastPlay);
	Position.m_LastPlaySeat = Observation.m_LastPlaySeat;
	Position.m_RoundOpen = Observation.m_RoundOpen;
	Position.m_CurrentSeat = Observation.m_Seat;
	Position.m_LandlordSeat = Observation.m_LandlordSeat;
	Position.m_ConsecutivePasses = 0;
	if(!Observation.m_RoundOpen)
	{
		for(size_t Index = Observation.m_aHistory.size(); Index > 0; Index--)
		{
			const CActionRecord &Record = Observation.m_aHistory[Index - 1];
			if(Record.m_Type == EActionType::PASS)
				Position.m_ConsecutivePasses++;
			else if(Record.m_Type == EActionType::PLAY)
				break;
		}
		if(Position.m_ConsecutivePasses >= Position.m_SeatCount - 1)
			Position.m_ConsecutivePasses = 0;
	}
	return Position;
}

double QuickCandidateScreenScore(const CBotObservation &Observation, const SMove &Move)
{
	int aAfter[RANK_COUNT];
	int aCurrent[RANK_COUNT] = {};
	for(const CCard &Card : Observation.m_Hand)
		aCurrent[Card.m_Rank]++;
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		aAfter[Rank] = aCurrent[Rank] - Move.m_aRemove[Rank];
	if(Move.m_Pass)
		return QualityOfCounts(aCurrent) - 0.35;
	const int CardsNow = static_cast<int>(Observation.m_Hand.size());
	double Score = QualityOfCounts(aAfter);
	if(Move.m_Shape.m_Cards == CardsNow)
		Score += 100.0;
	if(Move.m_Shape.m_Combination == COMBO_BOMB || Move.m_Shape.m_Combination == COMBO_ROCKET)
		Score -= 1.2;
	Score -= 0.02 * Move.m_Shape.m_MainRank;
	return Score;
}

std::vector<SMove> BuildExpertRootCandidates(const CBotObservation &Observation)
{
	std::vector<SMove> Candidates;
	const CPlay Previous = Observation.m_RoundOpen ? CPlay() : Observation.m_LastPlay;
	const std::vector<CPlay> Responses = LegalResponses(Observation.m_Hand, Previous);
	auto AddUnique = [&Candidates](const SMove &Move) {
		for(const SMove &Existing : Candidates)
		{
			if(Existing.m_Pass != Move.m_Pass)
				continue;
			if(Move.m_Pass)
				return;
			if(Existing.m_Shape.m_Combination != Move.m_Shape.m_Combination ||
				Existing.m_Shape.m_MainRank != Move.m_Shape.m_MainRank ||
				Existing.m_Shape.m_SequenceLength != Move.m_Shape.m_SequenceLength ||
				Existing.m_Shape.m_WingSize != Move.m_Shape.m_WingSize ||
				Existing.m_Shape.m_Cards != Move.m_Shape.m_Cards)
				continue;
			bool Same = true;
			for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			{
				if(Existing.m_aRemove[Rank] != Move.m_aRemove[Rank])
				{
					Same = false;
					break;
				}
			}
			if(Same)
				return;
		}
		Candidates.push_back(Move);
	};
	for(const CPlay &Play : Responses)
	{
		SMove Move;
		Move.m_Shape = ShapeOf(Play);
		for(const CCard &Card : Play.m_Cards)
			Move.m_aRemove[Card.m_Rank]++;
		AddUnique(Move);
	}
	if(!Observation.m_RoundOpen)
	{
		SMove Pass;
		Pass.m_Pass = true;
		AddUnique(Pass);
	}
	return Candidates;
}

SMove FallbackCandidate(const CBotObservation &Observation, const std::vector<SMove> &Candidates, bool &pHasAction)
{
	pHasAction = false;
	if(!Candidates.empty())
	{
		int Best = 0;
		double BestScore = -1e18;
		for(size_t Index = 0; Index < Candidates.size(); Index++)
		{
			const double Score = QuickCandidateScreenScore(Observation, Candidates[Index]);
			if(Score > BestScore)
			{
				BestScore = Score;
				Best = static_cast<int>(Index);
			}
		}
		pHasAction = true;
		return Candidates[Best];
	}
	SMove Pass;
	Pass.m_Pass = true;
	return Pass;
}

CAction BuildPlayAction(const CBotObservation &Observation, const SMove &Move, const CCardList &Hand)
{
	CAction Action;
	Action.m_Seat = Observation.m_Seat;
	Action.m_Type = Move.m_Pass ? EActionType::PASS : EActionType::PLAY;
	if(Move.m_Pass)
		return Action;
	// Convert rank removals back to concrete cards from the observed hand.
	CCardList Remaining = Hand;
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		int Need = Move.m_aRemove[Rank];
		for(auto It = Remaining.begin(); It != Remaining.end() && Need > 0;)
		{
			if(It->m_Rank == Rank)
			{
				Action.m_Cards.push_back(*It);
				It = Remaining.erase(It);
				Need--;
			}
			else
			{
				++It;
			}
		}
		if(Need > 0)
		{
			Action.m_Type = EActionType::PASS;
			Action.m_Cards.clear();
			return Action;
		}
	}
	return Action;
}

bool SampleExpertWorlds(const CBotObservation &Observation, const CBotSearchSettings &Settings,
	uint64_t Seed, std::vector<CWorld> &Worlds, int &Rejected)
{
	Worlds.clear();
	Rejected = 0;
	CCardList Pool;
	if(!BuildUnseenPoolExpert(Observation, Pool))
		return false;
	const int DesiredWorlds = Settings.m_Worlds;
	const int Attempts = std::max(DesiredWorlds * 8, DesiredWorlds + 8);
	for(int Attempt = 0; Attempt < Attempts && static_cast<int>(Worlds.size()) < DesiredWorlds; Attempt++)
	{
		CExpertPrng Rng(MixSeed(MixSeed(Seed, static_cast<uint64_t>(Attempt) + 1), 0x5EED));
		CWorld World;
		if(!AssignWorldExpert(Observation, Pool, Rng, World))
		{
			Rejected++;
			continue;
		}
		int PassContradictions = 0;
		if(!WorldMatchesHistoryStrict(Observation, World, PassContradictions))
		{
			Rejected++;
			continue;
		}
		int aInitial[MAX_SEATS][RANK_COUNT] = {};
		double Weight = WorldActionLikelihood(Observation, World, aInitial);
		if(Settings.m_PassImpliesNoBeat)
			Weight *= std::pow(0.72, static_cast<double>(std::min(PassContradictions, 6)));
		if(Weight <= 0.0)
			Weight = 1e-6;
		World.m_Weight = Weight;
		Worlds.push_back(World);
	}
	// Keep the most likely worlds. The likelihood is soft, so unlikely human
	// actions lower a world's rank without making it impossible.
	std::stable_sort(Worlds.begin(), Worlds.end(), [](const CWorld &Left, const CWorld &Right) {
		return Left.m_Weight > Right.m_Weight;
	});
	if(static_cast<int>(Worlds.size()) > DesiredWorlds)
		Worlds.resize(DesiredWorlds);
	return true;
}

} // namespace

CBotDecision ChooseExpertAction(const CBotObservation &Observation, const CBotSearchSettings &Settings,
	uint64_t Seed)
{
	CBotDecision Decision;
	Decision.m_Level = EBotLevel::EXPERT;
	Decision.m_Action.m_Seat = Observation.m_Seat;
	Decision.m_Action.m_Type = EActionType::PASS;

	if(Observation.m_State != ESessionState::PLAYING)
		return Decision;
	if(Observation.m_Seat < 0 || Observation.m_Seat >= Observation.m_SeatCount || Observation.m_LandlordSeat < 0)
	{
		Decision.m_FellBack = true;
		Decision.m_FallbackReason = EBotFallbackReason::INVALID_OBSERVATION;
		return Decision;
	}
	if(Settings.m_Worlds <= 0 || Settings.m_MaxDepth <= 0 || Settings.m_NodeBudget <= 0)
	{
		Decision.m_FellBack = true;
		Decision.m_FallbackReason = EBotFallbackReason::INVALID_SETTINGS;
		return Decision;
	}

	const std::vector<SMove> Candidates = BuildExpertRootCandidates(Observation);
	Decision.m_Candidates = static_cast<int>(Candidates.size());
	bool HasFallback = false;
	const SMove Fallback = FallbackCandidate(Observation, Candidates, HasFallback);
	if(!HasFallback)
	{
		Decision.m_Action = BuildPlayAction(Observation, Fallback, Observation.m_Hand);
		Decision.m_FellBack = true;
		Decision.m_FallbackReason = EBotFallbackReason::NO_CANDIDATES;
		return Decision;
	}

	const std::shared_ptr<const CBotNeuralModel> pModel = GetGlobalExpertModel();
	if(pModel)
	{
		CCardList UnseenPool;
		if(!BuildUnseenPoolExpert(Observation, UnseenPool))
		{
			Decision.m_Action = BuildPlayAction(Observation, Fallback, Observation.m_Hand);
			Decision.m_FellBack = true;
			Decision.m_FallbackReason = EBotFallbackReason::UNSEEN_POOL_FAILED;
			return Decision;
		}
		const int CandidateCount = static_cast<int>(Candidates.size());
		const int HandCards = static_cast<int>(Observation.m_Hand.size());
		int TotalRem = 0;
		for(int Seat = 0; Seat < Observation.m_SeatCount; Seat++)
			TotalRem += std::max(0, Observation.m_aHandCounts[Seat]);
		auto FinishNeural = [&](int BestIndex, double Value, int Nodes, int Simulations, int Worlds, int Rejected) {
			Decision.m_Action = BuildPlayAction(Observation, Candidates[BestIndex], Observation.m_Hand);
			Decision.m_Value = Value;
			Decision.m_Nodes = std::min(Settings.m_NodeBudget, std::max(1, Nodes));
			Decision.m_Simulations = std::max(1, Simulations);
			Decision.m_Worlds = std::max(1, Worlds);
			Decision.m_RejectedWorlds = Rejected;
			Decision.m_MaxDepthReached = TotalRem;
			Decision.m_UsedSearch = true;
			Decision.m_Coverage = 1.0;
			Decision.m_FellBack = false;
			Decision.m_FallbackReason = EBotFallbackReason::NONE;
			return Decision;
		};
		// Immediate one-play win shortcut.
		for(int Index = 0; Index < CandidateCount; Index++)
		{
			if(!Candidates[Index].m_Pass && Candidates[Index].m_Shape.m_Cards == HandCards)
				return FinishNeural(Index, 1.0, 1, 1, 1, 0);
		}
		if(CandidateCount == 1)
			return FinishNeural(0, 0.0, 1, 1, 1, 0);

		std::vector<CPlay> CandidatePlays(CandidateCount);
		std::vector<char> CandidateIsPass(CandidateCount, 0);
		for(int Index = 0; Index < CandidateCount; Index++)
		{
			if(Candidates[Index].m_Pass)
			{
				CandidateIsPass[Index] = 1;
				continue;
			}
			const CAction PlayAction = BuildPlayAction(Observation, Candidates[Index], Observation.m_Hand);
			if(PlayAction.m_Type == EActionType::PLAY)
			{
				CandidatePlays[Index] = EvaluatePlay(PlayAction.m_Cards);
				CandidateIsPass[Index] = 0;
			}
			else
			{
				CandidateIsPass[Index] = 1;
			}
		}
		std::vector<SNeuralActionEval> Evals;
		if(pModel->EvaluateObservation(Observation, CandidatePlays, CandidateIsPass, Evals))
		{
			std::vector<double> NnScores(CandidateCount, 0.0);
			for(int Index = 0; Index < CandidateCount; Index++)
				NnScores[Index] = Evals[Index].Score();
			std::vector<int> Order(CandidateCount);
			for(int Index = 0; Index < CandidateCount; Index++)
				Order[Index] = Index;
			std::stable_sort(Order.begin(), Order.end(), [&](int Left, int Right) {
				return NnScores[Left] > NnScores[Right];
			});
			int BestIdx = Order[0];
			double BestScore = NnScores[BestIdx];
			int ExactNodes = 0;
			int ExactSims = 1;
			int WorldsUsed = 1;
			int RejectedWorlds = 0;
			const int ExactBudget = std::min(Settings.m_NodeBudget, 8000);
			bool SolvedExactOverlay = false;

			// Exact Overlay 1: zero-hidden-information endgames (revealed landlord
			// seen from a farmer seat, or both other seats public).
			const bool ActorIsFarmer = Observation.m_Seat != Observation.m_LandlordSeat;
			const bool LandlordRevealed = IsSeatPublic(Observation, Observation.m_LandlordSeat);
			const int OtherA = (Observation.m_Seat + 1) % Observation.m_SeatCount;
			const int OtherB = (Observation.m_Seat + 2) % Observation.m_SeatCount;
			const bool BothOthersPublic = IsSeatPublic(Observation, OtherA) && IsSeatPublic(Observation, OtherB);
			if(Observation.m_SeatCount == 3 && TotalRem <= 14 && ((ActorIsFarmer && LandlordRevealed) || BothOthersPublic))
			{
				CWorld ExactWorld;
				bool ValidExact = true;
				for(int Seat = 0; Seat < 3; Seat++)
				{
					for(int Rank = 0; Rank < RANK_COUNT; Rank++)
						ExactWorld.m_aCounts[Seat][Rank] = 0;
					if(Seat == Observation.m_Seat)
					{
						for(const CCard &Card : Observation.m_Hand)
							ExactWorld.m_aCounts[Seat][Card.m_Rank]++;
					}
					else if(IsSeatPublic(Observation, Seat))
					{
						for(const CCard &Card : Observation.m_aPublicHands[Seat])
							ExactWorld.m_aCounts[Seat][Card.m_Rank]++;
					}
					else
					{
						for(const CCard &Card : UnseenPool)
							ExactWorld.m_aCounts[Seat][Card.m_Rank]++;
					}
					int HandTotal = 0;
					for(int Rank = 0; Rank < RANK_COUNT; Rank++)
						HandTotal += ExactWorld.m_aCounts[Seat][Rank];
					if(HandTotal != Observation.m_aHandCounts[Seat])
					{
						ValidExact = false;
						break;
					}
				}
				if(ValidExact)
				{
					CExactSolver OverlaySolver(ExactNodes, ExactBudget, 8192);
					const CSimPosition BasePos = MakeSimPositionExpert(Observation, ExactWorld);
					for(int Idx : Order)
					{
						if(ExactNodes >= ExactBudget)
							break;
						CSimPosition Child = BasePos;
						ApplySimMove(Child, Observation.m_Seat, Candidates[Idx]);
						const int LandlordVal = OverlaySolver.Solve(Child, ExactBudget, 14);
						if(LandlordVal == UNKNOWN)
							continue;
						const int ActorVal = ActorIsFarmer ? -LandlordVal : LandlordVal;
						ExactSims++;
						if(ActorVal == 1)
						{
							BestIdx = Idx;
							BestScore = 1.0;
							SolvedExactOverlay = true;
							break;
						}
					}
				}
			}

			// Exact Overlay 2: small unrevealed endgame exact solve over sampled worlds (<= 9 cards).
			if(!SolvedExactOverlay && TotalRem <= 9 && Settings.m_NodeBudget >= 500)
			{
				CBotSearchSettings SmallSettings = Settings;
				SmallSettings.m_Worlds = std::min(Settings.m_Worlds, 8);
				std::vector<CWorld> SmallWorlds;
				int SmallRejected = 0;
				if(SampleExpertWorlds(Observation, SmallSettings, Seed, SmallWorlds, SmallRejected))
				{
					WorldsUsed = static_cast<int>(SmallWorlds.size());
					RejectedWorlds = SmallRejected;
					const int K = std::min(CandidateCount, std::min(6, static_cast<int>(Order.size())));
					const int ExactCap = std::min(Settings.m_NodeBudget, 6000);
					std::vector<double> ExactWeightSum(K, 0.0);
					std::vector<double> ExactSum(K, 0.0);
					int FullSolvedWorlds = 0;
					// Reuse one L2-friendly transposition table across all worlds
					// (SExactKey includes all three hands so worlds never collide).
					CExactSolver WorldSolver(ExactNodes, ExactCap, 4096);
					for(const CWorld &World : SmallWorlds)
					{
						const double W = WorldWeight(World);
						const CSimPosition BasePos = MakeSimPositionExpert(Observation, World);
						bool WorldAllSolved = true;
						std::vector<int> WorldVals(K, 0);
						for(int c = 0; c < K; c++)
						{
							if(ExactNodes >= ExactCap)
							{
								WorldAllSolved = false;
								break;
							}
							const int Idx = Order[c];
							CSimPosition Child = BasePos;
							ApplySimMove(Child, Observation.m_Seat, Candidates[Idx]);
							const int LandlordVal = WorldSolver.Solve(Child, ExactCap, 9);
							if(LandlordVal == UNKNOWN)
							{
								WorldAllSolved = false;
								break;
							}
							const int ActorVal = ActorIsFarmer ? -LandlordVal : LandlordVal;
							WorldVals[c] = ActorVal;
							ExactSims++;
						}
						if(WorldAllSolved)
						{
							FullSolvedWorlds++;
							for(int c = 0; c < K; c++)
							{
								ExactWeightSum[c] += W;
								ExactSum[c] += WorldVals[c] * W;
							}
						}
					}
					if(FullSolvedWorlds > 0 && FullSolvedWorlds >= std::min(4, static_cast<int>(SmallWorlds.size())))
					{
						int BlendBestIdx = BestIdx;
						double BlendBestScore = -1e18;
						for(int c = 0; c < K; c++)
						{
							if(ExactWeightSum[c] <= 0.0)
								continue;
							const double ExactMean = ExactSum[c] / ExactWeightSum[c];
							const double Blend = 0.70 * ExactMean + 0.30 * NnScores[Order[c]];
							if(Blend > BlendBestScore)
							{
								BlendBestScore = Blend;
								BlendBestIdx = Order[c];
							}
						}
						if(BlendBestScore > -1e17)
						{
							BestIdx = BlendBestIdx;
							BestScore = BlendBestScore;
						}
					}
				}
			}
			Decision.m_Candidates = CandidateCount;
			return FinishNeural(BestIdx, BestScore, ExactNodes, ExactSims, WorldsUsed, RejectedWorlds);
		}
	}

	std::vector<CWorld> Worlds;
	int Rejected = 0;
	if(!SampleExpertWorlds(Observation, Settings, Seed, Worlds, Rejected))
	{
		Decision.m_Action = BuildPlayAction(Observation, Fallback, Observation.m_Hand);
		Decision.m_FellBack = true;
		Decision.m_FallbackReason = EBotFallbackReason::UNSEEN_POOL_FAILED;
		return Decision;
	}
	if(Worlds.empty())
	{
		Decision.m_Action = BuildPlayAction(Observation, Fallback, Observation.m_Hand);
		Decision.m_RejectedWorlds = Rejected;
		Decision.m_FellBack = true;
		Decision.m_FallbackReason = EBotFallbackReason::NO_WORLDS;
		return Decision;
	}
	Decision.m_Worlds = static_cast<int>(Worlds.size());
	Decision.m_RejectedWorlds = Rejected;

	const int CandidateCount = static_cast<int>(Candidates.size());
	std::vector<CCandidateValue> ScreenValues(CandidateCount);
	int Nodes = 0;
	int Simulations = 0;
	int MaxDepthReached = 0;
	CExactSolver ExactSolver(Nodes, Settings.m_NodeBudget);

	// Stage 1: screen every legal root candidate with a fair share of the
	// bounded screen budget on world 0. Dividing the remaining budget by the
	// remaining candidates guarantees that a long candidate list cannot leave
	// tail candidates (including PASS, low singles/pairs, or bombs) unmeasured.
	const int ScreenPly = std::min(Settings.m_MaxDepth, 12);
	const int ScreenBudget = std::max(1, Settings.m_NodeBudget / 3);
	for(int CandidateIndex = 0; CandidateIndex < CandidateCount && Nodes < ScreenBudget; CandidateIndex++)
	{
		const int RemainingCandidates = std::max(1, CandidateCount - CandidateIndex);
		const int FairShare = std::max(1, (ScreenBudget - Nodes) / RemainingCandidates);
		const SMove &Candidate = Candidates[CandidateIndex];
		CExpertPrng Rng(MixSeed(MixSeed(Seed, static_cast<uint64_t>(CandidateIndex) + 1), 0xA11CE));
		CSimPosition Position = MakeSimPositionExpert(Observation, Worlds[0]);
		ApplySimMove(Position, Observation.m_Seat, Candidate);
		const CRolloutResult Result = RunExpertRollout(Position, Rng, Observation.m_Seat,
			ScreenPly, 0.0, std::min(ScreenBudget, Nodes + FairShare), Nodes, nullptr);
		const double Weight = WorldWeight(Worlds[0]);
		ScreenValues[CandidateIndex].m_Sum += Result.m_Value * Weight;
		ScreenValues[CandidateIndex].m_WeightSum += Weight;
		ScreenValues[CandidateIndex].m_Count++;
		Simulations++;
		MaxDepthReached = std::max(MaxDepthReached, Result.m_Depth);
	}

	// Keep candidates by the measured screen value. Immediate wins are always
	// ranked first; heuristic quick scores only break exact ties.
	std::vector<int> Order(CandidateCount);
	for(int Index = 0; Index < CandidateCount; Index++)
		Order[Index] = Index;
	const int HandCards = static_cast<int>(Observation.m_Hand.size());
	std::stable_sort(Order.begin(), Order.end(), [&](int Left, int Right) {
		const bool LeftWin = !Candidates[Left].m_Pass && Candidates[Left].m_Shape.m_Cards == HandCards;
		const bool RightWin = !Candidates[Right].m_Pass && Candidates[Right].m_Shape.m_Cards == HandCards;
		if(LeftWin != RightWin)
			return LeftWin;
		const double LeftMean = ScreenValues[Left].Mean();
		const double RightMean = ScreenValues[Right].Mean();
		if(LeftMean != RightMean)
			return LeftMean > RightMean;
		return QuickCandidateScreenScore(Observation, Candidates[Left]) >
			QuickCandidateScreenScore(Observation, Candidates[Right]);
	});
	const int KeepLimit = std::min(CandidateCount, std::max(Settings.m_MaxCandidates, 12));
	std::vector<int> Keep;
	Keep.reserve(KeepLimit);
	std::vector<char> Used(CandidateCount, 0);
	auto AddKeep = [&](int Index) {
		if(Index >= 0 && Index < CandidateCount && !Used[Index] && static_cast<int>(Keep.size()) < KeepLimit)
		{
			Used[Index] = 1;
			Keep.push_back(Index);
		}
	};
	// Preserve structural categories even when their screen mean is noisy:
	// immediate wins, PASS, the lowest single/pair, then one best-measured
	// representative of every combination still available.
	for(int Index : Order)
	{
		if(!Candidates[Index].m_Pass && Candidates[Index].m_Shape.m_Cards == HandCards)
			AddKeep(Index);
	}
	for(int Index = 0; Index < CandidateCount; Index++)
	{
		if(Candidates[Index].m_Pass)
		{
			AddKeep(Index);
			break;
		}
	}
	int LowestSingle = -1;
	int LowestPair = -1;
	for(int Index = 0; Index < CandidateCount; Index++)
	{
		if(Candidates[Index].m_Pass)
			continue;
		const ECombination Combination = Candidates[Index].m_Shape.m_Combination;
		if(Combination == COMBO_SINGLE &&
			(LowestSingle < 0 ||
				Candidates[Index].m_Shape.m_MainRank < Candidates[LowestSingle].m_Shape.m_MainRank))
			LowestSingle = Index;
		if(Combination == COMBO_PAIR &&
			(LowestPair < 0 ||
				Candidates[Index].m_Shape.m_MainRank < Candidates[LowestPair].m_Shape.m_MainRank))
			LowestPair = Index;
	}
	AddKeep(LowestSingle);
	AddKeep(LowestPair);
	bool aComboSeen[16] = {};
	for(int Index : Order)
	{
		if(Candidates[Index].m_Pass)
			continue;
		const int Combination = static_cast<int>(Candidates[Index].m_Shape.m_Combination);
		if(Combination <= 0 || Combination >= 16 || aComboSeen[Combination])
			continue;
		aComboSeen[Combination] = true;
		AddKeep(Index);
	}
	for(int Index : Order)
	{
		if(static_cast<int>(Keep.size()) >= KeepLimit)
			break;
		AddKeep(Index);
	}

	std::vector<CCandidateValue> FinalValues(CandidateCount);
	const int Playouts = std::max(1, Settings.m_PlayoutsPerWorld);
	if(!Keep.empty())
	{
		const int TotalStreams = static_cast<int>(Worlds.size()) * Playouts;
		for(int Stream = 0; Stream < TotalStreams && Nodes < Settings.m_NodeBudget; Stream++)
		{
			const int WorldIndex = Stream / Playouts;
			const int Playout = Stream % Playouts;
			for(int Offset = 0; Offset < static_cast<int>(Keep.size()) && Nodes < Settings.m_NodeBudget; Offset++)
			{
				const int CandidateIndex = Keep[(Offset + Stream) % Keep.size()];
				const SMove &Candidate = Candidates[CandidateIndex];
				CExpertPrng Rng(MixSeed(MixSeed(Seed,
					static_cast<uint64_t>(WorldIndex) * 131 + static_cast<uint64_t>(CandidateIndex) * 17 +
						static_cast<uint64_t>(Playout) + 1),
					0xA11CE));
				// Base stream for common random numbers: depends only on
				// (world, playout), never on the candidate index.
				const uint64_t CommonSeed = MixSeed(MixSeed(Seed,
					static_cast<uint64_t>(WorldIndex) * 131 + static_cast<uint64_t>(Playout) + 1),
					0xC0FFEE);
				CSimPosition Position = MakeSimPositionExpert(Observation, Worlds[WorldIndex]);
				ApplySimMove(Position, Observation.m_Seat, Candidate);
				const double Noise = Playout == 0 ? 0.0 : 0.22;
				const CRolloutResult Result = RunExpertRollout(Position, Rng, Observation.m_Seat,
					Settings.m_MaxDepth, Noise, Settings.m_NodeBudget, Nodes, &ExactSolver, CommonSeed);
				const double Weight = WorldWeight(Worlds[WorldIndex]);
				FinalValues[CandidateIndex].m_Sum += Result.m_Value * Weight;
				FinalValues[CandidateIndex].m_WeightSum += Weight;
				FinalValues[CandidateIndex].m_Count++;
				Simulations++;
				MaxDepthReached = std::max(MaxDepthReached, Result.m_Depth);
			}
		}
	}

	int Best = -1;
	double BestMean = -1e18;
	for(int CandidateIndex = 0; CandidateIndex < CandidateCount; CandidateIndex++)
	{
		if(FinalValues[CandidateIndex].m_Count > 0)
		{
			const double Mean = FinalValues[CandidateIndex].Mean();
			if(Best < 0 || Mean > BestMean)
			{
				Best = CandidateIndex;
				BestMean = Mean;
			}
		}
	}
	if(Best < 0)
	{
		for(int CandidateIndex = 0; CandidateIndex < CandidateCount; CandidateIndex++)
		{
			if(ScreenValues[CandidateIndex].m_Count > 0)
			{
				const double Mean = ScreenValues[CandidateIndex].Mean();
				if(Best < 0 || Mean > BestMean)
				{
					Best = CandidateIndex;
					BestMean = Mean;
				}
			}
		}
	}
	if(Best < 0)
	{
		Decision.m_Action = BuildPlayAction(Observation, Fallback, Observation.m_Hand);
		Decision.m_Nodes = Nodes;
		Decision.m_Simulations = Simulations;
		Decision.m_MaxDepthReached = MaxDepthReached;
		Decision.m_RejectedWorlds = Rejected;
		Decision.m_FellBack = true;
		Decision.m_FallbackReason = EBotFallbackReason::NO_ACTION;
		return Decision;
	}

	const double ExpectedStreams = static_cast<double>(Playouts) * static_cast<double>(Worlds.size());
	double Coverage = 0.0;
	if(FinalValues[Best].m_Count > 0)
		Coverage = std::min(1.0, static_cast<double>(FinalValues[Best].m_Count) / std::max(1.0, ExpectedStreams));
	else if(ScreenValues[Best].m_Count > 0)
		Coverage = 0.0;
	Decision.m_Action = BuildPlayAction(Observation, Candidates[Best], Observation.m_Hand);
	Decision.m_Value = BestMean;
	Decision.m_Nodes = Nodes;
	Decision.m_Simulations = Simulations;
	Decision.m_MaxDepthReached = MaxDepthReached;
	Decision.m_UsedSearch = FinalValues[Best].m_Count > 0 || ScreenValues[Best].m_Count > 0;
	Decision.m_Coverage = Coverage;
	Decision.m_FellBack = false;
	Decision.m_FallbackReason = EBotFallbackReason::NONE;
	return Decision;
}

namespace expert_test
{
SExactResult SolveExact(const SExactQuery &Query, int NodeLimit)
{
	SExactResult Result;
	if(Query.m_LandlordSeat < 0 || Query.m_LandlordSeat >= Query.m_SeatCount ||
		Query.m_ActingSeat < 0 || Query.m_ActingSeat >= Query.m_SeatCount || Query.m_SeatCount != 3)
		return Result;
	CSimPosition Position;
	Position.m_SeatCount = Query.m_SeatCount;
	Position.m_LandlordSeat = Query.m_LandlordSeat;
	Position.m_CurrentSeat = Query.m_ActingSeat;
	Position.m_LastPlay = ShapeOf(Query.m_LastPlay);
	Position.m_LastPlaySeat = Query.m_LastPlaySeat;
	Position.m_RoundOpen = Query.m_RoundOpen;
	Position.m_ConsecutivePasses = Query.m_ConsecutivePasses;
	for(int Seat = 0; Seat < Query.m_SeatCount; Seat++)
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			Position.m_aCounts[Seat][Rank] = Query.m_aCounts[Seat][Rank];
	if(Query.m_RoundOpen)
	{
		Position.m_LastPlay = CPlayShape();
		Position.m_LastPlaySeat = -1;
		Position.m_ConsecutivePasses = 0;
	}

	// Solve the whole position first so the reported game value never depends
	// on the order in which root moves are enumerated.
	const bool ActorLandlord = Query.m_ActingSeat == Query.m_LandlordSeat;
	int Nodes = 0;
	CExactSolver Solver(Nodes, std::max(1, NodeLimit));
	const int LandlordValue = Solver.Solve(Position, NodeLimit);
	Result.m_LandlordValue = LandlordValue;
	Result.m_ActorValue = LandlordValue == UNKNOWN ? UNKNOWN :
								(ActorLandlord ? LandlordValue : -LandlordValue);

	std::vector<SMove> Roots;
	GenerateMoves(Position, Query.m_ActingSeat, Roots, true);
	if(!Query.m_RoundOpen)
	{
		SMove Pass;
		Pass.m_Pass = true;
		Roots.push_back(Pass);
	}
	for(const SMove &Move : Roots)
	{
		SRootValue Root;
		Root.m_Pass = Move.m_Pass;
		Root.m_aRemove = Move.m_aRemove;
		Root.m_Combination = Move.m_Shape.m_Combination;
		Root.m_MainRank = Move.m_Shape.m_MainRank;
		Root.m_SequenceLength = Move.m_Shape.m_SequenceLength;
		Root.m_WingSize = Move.m_Shape.m_WingSize;
		Root.m_Cards = Move.m_Shape.m_Cards;
		if(LandlordValue == UNKNOWN || TotalCards(Position) > EXACT_CARDS_LIMIT || Nodes >= NodeLimit)
		{
			Root.m_Value = UNKNOWN;
			Result.m_aRoots.push_back(Root);
			continue;
		}
		CSimPosition Child = Position;
		ApplySimMove(Child, Query.m_ActingSeat, Move);
		const int ChildLandlord = Solver.Solve(Child, NodeLimit);
		Root.m_Value = ChildLandlord == UNKNOWN ? UNKNOWN :
													 (ActorLandlord ? ChildLandlord : -ChildLandlord);
		Result.m_aRoots.push_back(Root);
	}
	return Result;
}

std::vector<SWorldSample> SampleWorlds(const CBotObservation &Observation,
	const CBotSearchSettings &Settings, uint64_t Seed)
{
	std::vector<SWorldSample> Out;
	std::vector<CWorld> Worlds;
	int Rejected = 0;
	if(!SampleExpertWorlds(Observation, Settings, Seed, Worlds, Rejected))
		return Out;
	for(const CWorld &World : Worlds)
	{
		SWorldSample Sample;
		for(int Seat = 0; Seat < MAX_SEATS; Seat++)
			for(int Rank = 0; Rank < RANK_COUNT; Rank++)
				Sample.m_aCounts[Seat][Rank] = World.m_aCounts[Seat][Rank];
		Sample.m_Weight = World.m_Weight;
		Out.push_back(Sample);
	}
	return Out;
}
} // namespace expert_test

} // namespace doudizhu
