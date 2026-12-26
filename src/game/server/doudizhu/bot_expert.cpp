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
constexpr int EXACT_TABLE_SIZE = 1 << 15; // 32768 entries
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

bool IsTeammateSeat(int A, int B, int LandlordSeat)
{
	return A >= 0 && B >= 0 && A != B && A != LandlordSeat && B != LandlordSeat;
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

// Complete exact two-team zero-sum minimax endgame solver with transposition table.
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
	int Solve(const CSimPosition &Position, int NodeLimit, int MaxCards)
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
		// Immediate win shortcut before sorting.
		for(const SMove &Move : Moves)
		{
			if(!Move.m_Pass && Move.m_Shape.m_Cards == CurrentCards)
			{
				const int WinVal = LandlordTurn ? 1 : -1;
				Slot = static_cast<size_t>(Hash) & m_TableMask;
				for(int Probe = 0; Probe < 128; Probe++)
				{
					if(!m_Table[Slot].m_Valid || m_Table[Slot].m_Key == Key)
					{
						m_Table[Slot].m_Key = Key;
						m_Table[Slot].m_Result = static_cast<int8_t>(WinVal);
						m_Table[Slot].m_Valid = 1;
						break;
					}
					Slot = (Slot + 1) & m_TableMask;
				}
				return WinVal;
			}
		}

		// Order moves for rapid alpha-beta cutoff: big non-bomb sheds first,
		// teammate pass early when mate holds <= 2 cards, bombs later.
		const bool MateLeadsNearWin = !Position.m_RoundOpen &&
			IsTeammateSeat(Position.m_LastPlaySeat, Seat, Position.m_LandlordSeat) &&
			HandCards(Position, Position.m_LastPlaySeat) <= 2;
		std::sort(Moves.begin(), Moves.end(), [&](const SMove &Left, const SMove &Right) {
			if(MateLeadsNearWin && Left.m_Pass != Right.m_Pass)
				return Left.m_Pass;
			const bool LeftBomb = !Left.m_Pass &&
				(Left.m_Shape.m_Combination == COMBO_BOMB || Left.m_Shape.m_Combination == COMBO_ROCKET);
			const bool RightBomb = !Right.m_Pass &&
				(Right.m_Shape.m_Combination == COMBO_BOMB || Right.m_Shape.m_Combination == COMBO_ROCKET);
			if(LeftBomb != RightBomb)
				return !LeftBomb;
			if(Left.m_Shape.m_Cards != Right.m_Shape.m_Cards)
				return Left.m_Shape.m_Cards > Right.m_Shape.m_Cards;
			if(Left.m_Shape.m_MainRank != Right.m_Shape.m_MainRank)
				return Left.m_Shape.m_MainRank > Right.m_Shape.m_MainRank;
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
				if(!m_Table[Slot].m_Valid || m_Table[Slot].m_Key == Key)
				{
					m_Table[Slot].m_Key = Key;
					m_Table[Slot].m_Result = static_cast<int8_t>(Result);
					m_Table[Slot].m_Valid = 1;
					break;
				}
				Slot = (Slot + 1) & m_TableMask;
			}
		}
		return Result;
	}
};

struct CWorld
{
	int m_aCounts[MAX_SEATS][RANK_COUNT] = {};
	CCardList m_aHands[MAX_SEATS];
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

// Reconstructs the unseen card pool from public facts only.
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
			for(const CCard &Card : Observation.m_aPublicHands[Seat])
				RemoveExact(Card);
			SampleCount = 0;
		}
		else if(Seat == Observation.m_LandlordSeat && Observation.m_BottomPublic)
		{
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

void GetOtherSeatsOrdered(const CBotObservation &Observation, int &Other1, int &Other2)
{
	const int L = Observation.m_LandlordSeat >= 0 ? Observation.m_LandlordSeat : 0;
	const int LDown = (L + 1) % Observation.m_SeatCount;
	const int LUp = (L + 2) % Observation.m_SeatCount;
	if(Observation.m_Seat == L)
	{
		Other1 = LDown;
		Other2 = LUp;
	}
	else if(Observation.m_Seat == LDown)
	{
		Other1 = L;
		Other2 = LUp;
	}
	else
	{
		Other1 = L;
		Other2 = LDown;
	}
}

double ExpectedCountFromBelief54(const float *pBel54, int Rank)
{
	if(!pBel54)
		return 0.5;
	if(Rank < 13)
	{
		double Sum = 0.0;
		for(int K = 0; K < 4; K++)
			Sum += static_cast<double>(pBel54[Rank * 4 + K]);
		return Sum;
	}
	return static_cast<double>(pBel54[Rank == RANK_BLACK_JOKER ? 52 : 53]);
}

// Assigns unseen cards to the two other seats respecting revealed hands,
// unplayed bottom cards pinned to the landlord, exact hand counts, and optional
// neural belief probabilities (DouZero+ belief head).
bool AssignWorldBelief(const CBotObservation &Observation, const CCardList &Pool,
	const float *pBelief108, CExpertPrng &Rng, CWorld &World)
{
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			World.m_aCounts[Seat][Rank] = 0;
		World.m_aHands[Seat].clear();
	}
	World.m_aHands[Observation.m_Seat] = Observation.m_Hand;
	for(const CCard &Card : Observation.m_Hand)
		World.m_aCounts[Observation.m_Seat][Card.m_Rank]++;

	int Other1 = -1;
	int Other2 = -1;
	GetOtherSeatsOrdered(Observation, Other1, Other2);
	int aNeed[2] = {0, 0};
	const int aTargets[2] = {Other1, Other2};
	for(int k = 0; k < 2; k++)
	{
		const int Seat = aTargets[k];
		if(IsSeatPublic(Observation, Seat))
		{
			World.m_aHands[Seat] = Observation.m_aPublicHands[Seat];
			for(const CCard &Card : Observation.m_aPublicHands[Seat])
				World.m_aCounts[Seat][Card.m_Rank]++;
			aNeed[k] = 0;
			continue;
		}
		int Count = Observation.m_aHandCounts[Seat];
		if(Count < 0)
			return false;
		if(Seat == Observation.m_LandlordSeat && Observation.m_BottomPublic)
		{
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
				World.m_aHands[Seat].push_back(Card);
				World.m_aCounts[Seat][Card.m_Rank]++;
				Count--;
			}
		}
		if(Count < 0)
			return false;
		aNeed[k] = Count;
	}
	if(aNeed[0] + aNeed[1] != static_cast<int>(Pool.size()))
		return false;

	CCardList Shuffled = Pool;
	ShuffleAny(Shuffled, Rng);
	int Rem0 = aNeed[0];
	int Rem1 = aNeed[1];
	for(const CCard &Card : Shuffled)
	{
		int Pick = 0;
		if(Rem0 == 0)
			Pick = 1;
		else if(Rem1 == 0)
			Pick = 0;
		else if(pBelief108 != nullptr)
		{
			const double E0 = ExpectedCountFromBelief54(pBelief108, Card.m_Rank);
			const double E1 = ExpectedCountFromBelief54(pBelief108 + 54, Card.m_Rank);
			const double W0 = (E0 + 0.20) * static_cast<double>(Rem0);
			const double W1 = (E1 + 0.20) * static_cast<double>(Rem1);
			const double P0 = W0 / (W0 + W1);
			Pick = Rng.Unit() < P0 ? 0 : 1;
		}
		else
		{
			const double P0 = static_cast<double>(Rem0) / static_cast<double>(Rem0 + Rem1);
			Pick = Rng.Unit() < P0 ? 0 : 1;
		}
		const int Seat = aTargets[Pick];
		World.m_aHands[Seat].push_back(Card);
		World.m_aCounts[Seat][Card.m_Rank]++;
		if(Pick == 0)
			Rem0--;
		else
			Rem1--;
	}
	for(int k = 0; k < 2; k++)
		SortCards(World.m_aHands[aTargets[k]]);
	return Rem0 == 0 && Rem1 == 0;
}

double BeliefWorldWeight(const CBotObservation &Observation, const CWorld &World, const float *pBelief108)
{
	if(!pBelief108)
		return 1.0;
	int Other1 = -1;
	int Other2 = -1;
	GetOtherSeatsOrdered(Observation, Other1, Other2);
	double LogProb = 0.0;
	const int aTargets[2] = {Other1, Other2};
	for(int k = 0; k < 2; k++)
	{
		const float *pB = pBelief108 + k * 54;
		const int *pC = World.m_aCounts[aTargets[k]];
		for(int R = 0; R < 13; R++)
		{
			for(int Slot = 0; Slot < 4; Slot++)
			{
				const double P = std::max(0.03, std::min(0.97, static_cast<double>(pB[R * 4 + Slot])));
				LogProb += (pC[R] > Slot) ? std::log(P) : std::log(1.0 - P);
			}
		}
		for(int J = 0; J < 2; J++)
		{
			const double P = std::max(0.03, std::min(0.97, static_cast<double>(pB[52 + J])));
			LogProb += (pC[RANK_BLACK_JOKER + J] > 0) ? std::log(P) : std::log(1.0 - P);
		}
	}
	// Tempered likelihood keeps world weights smooth and non-degenerate.
	return std::exp(std::max(-20.0, std::min(20.0, LogProb * 0.12)));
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

std::vector<SMove> BuildUniqueRootCandidates(const CBotObservation &Observation)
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
			if(Existing.m_aRemove == Move.m_aRemove)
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

CAction BuildPlayAction(const CBotObservation &Observation, const SMove &Move, const CCardList &Hand)
{
	CAction Action;
	Action.m_Seat = Observation.m_Seat;
	Action.m_Type = Move.m_Pass ? EActionType::PASS : EActionType::PLAY;
	if(Move.m_Pass)
		return Action;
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

bool SampleBeliefWorlds(const CBotObservation &Observation, const CBotSearchSettings &Settings,
	uint64_t Seed, const float *pBelief108, std::vector<CWorld> &Worlds, int &Rejected)
{
	Worlds.clear();
	Rejected = 0;
	CCardList Pool;
	if(!BuildUnseenPoolExpert(Observation, Pool))
		return false;
	const int DesiredWorlds = std::max(1, Settings.m_Worlds);
	const int Attempts = std::max(DesiredWorlds * 6, DesiredWorlds + 6);
	for(int Attempt = 0; Attempt < Attempts && static_cast<int>(Worlds.size()) < DesiredWorlds; Attempt++)
	{
		CExpertPrng Rng(MixSeed(MixSeed(Seed, static_cast<uint64_t>(Attempt) + 1), 0x5EED));
		CWorld World;
		if(!AssignWorldBelief(Observation, Pool, pBelief108, Rng, World))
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
		double Weight = BeliefWorldWeight(Observation, World, pBelief108);
		if(Settings.m_PassImpliesNoBeat)
			Weight *= std::pow(0.72, static_cast<double>(std::min(PassContradictions, 6)));
		World.m_Weight = std::max(1e-6, Weight);
		Worlds.push_back(std::move(World));
	}
	std::stable_sort(Worlds.begin(), Worlds.end(), [](const CWorld &Left, const CWorld &Right) {
		return Left.m_Weight > Right.m_Weight;
	});
	if(static_cast<int>(Worlds.size()) > DesiredWorlds)
		Worlds.resize(DesiredWorlds);
	return true;
}

} // namespace

CBotDecision ChooseNeuralPlayAction(const CBotObservation &Observation, EBotLevel Level,
	const CBotSearchSettings &Settings, uint64_t Seed)
{
	CBotDecision Decision;
	Decision.m_Level = Level;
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

	const std::vector<SMove> Candidates = BuildUniqueRootCandidates(Observation);
	const int CandidateCount = static_cast<int>(Candidates.size());
	Decision.m_Candidates = CandidateCount;
	if(CandidateCount == 0)
	{
		Decision.m_FellBack = true;
		Decision.m_FallbackReason = EBotFallbackReason::NO_CANDIDATES;
		return Decision;
	}

	// Minimal safe legal move when model or public counts are invalid (no heuristic AI).
	const int HandCardsNow = static_cast<int>(Observation.m_Hand.size());
	auto SafeLegalIndex = [&]() -> int {
		for(int i = 0; i < CandidateCount; i++)
		{
			if(!Candidates[i].m_Pass && Candidates[i].m_Shape.m_Cards == HandCardsNow)
				return i;
		}
		if(!Observation.m_RoundOpen)
		{
			for(int i = 0; i < CandidateCount; i++)
				if(Candidates[i].m_Pass)
					return i;
		}
		return 0;
	};

	int TotalRem = 0;
	for(int Seat = 0; Seat < Observation.m_SeatCount; Seat++)
		TotalRem += std::max(0, Observation.m_aHandCounts[Seat]);

	auto FinishNeural = [&](int BestIndex, double Value, int Nodes, int Simulations, int Worlds, int Rejected, bool UsedSearch) {
		Decision.m_Action = BuildPlayAction(Observation, Candidates[BestIndex], Observation.m_Hand);
		Decision.m_Value = Value;
		Decision.m_Nodes = std::min(Settings.m_NodeBudget, std::max(1, Nodes));
		Decision.m_Simulations = std::max(1, Simulations);
		Decision.m_Worlds = std::max(1, Worlds);
		Decision.m_RejectedWorlds = Rejected;
		Decision.m_MaxDepthReached = TotalRem;
		Decision.m_UsedSearch = UsedSearch;
		Decision.m_Coverage = UsedSearch ? 1.0 : -1.0;
		Decision.m_FellBack = false;
		Decision.m_FallbackReason = EBotFallbackReason::NONE;
		return Decision;
	};

	CCardList UnseenPool;
	if(!BuildUnseenPoolExpert(Observation, UnseenPool))
	{
		Decision.m_Action = BuildPlayAction(Observation, Candidates[SafeLegalIndex()], Observation.m_Hand);
		Decision.m_FellBack = true;
		Decision.m_FallbackReason = EBotFallbackReason::UNSEEN_POOL_FAILED;
		return Decision;
	}

	// Immediate one-play win shortcut for all neural tiers.
	for(int Index = 0; Index < CandidateCount; Index++)
	{
		if(!Candidates[Index].m_Pass && Candidates[Index].m_Shape.m_Cards == HandCardsNow)
			return FinishNeural(Index, 1.0, 1, 1, 1, 0, Level != EBotLevel::BASIC);
	}
	if(CandidateCount == 1)
		return FinishNeural(0, 0.0, 1, 1, 1, 0, Level != EBotLevel::BASIC);

	const std::shared_ptr<const CBotNeuralModel> pModel = GetGlobalExpertModel();
	if(!pModel)
	{
		Decision.m_Action = BuildPlayAction(Observation, Candidates[SafeLegalIndex()], Observation.m_Hand);
		Decision.m_FellBack = true;
		Decision.m_FallbackReason = EBotFallbackReason::NO_MODEL;
		return Decision;
	}

	std::vector<CPlay> CandidatePlays(CandidateCount);
	std::vector<char> CandidateIsPass(CandidateCount, 0);
	std::vector<CAction> CandidateActions(CandidateCount);
	for(int Index = 0; Index < CandidateCount; Index++)
	{
		CandidateActions[Index] = BuildPlayAction(Observation, Candidates[Index], Observation.m_Hand);
		if(Candidates[Index].m_Pass || CandidateActions[Index].m_Type != EActionType::PLAY)
		{
			CandidateIsPass[Index] = 1;
		}
		else
		{
			CandidatePlays[Index] = EvaluatePlay(CandidateActions[Index].m_Cards);
			CandidateIsPass[Index] = 0;
		}
	}

	std::vector<SNeuralActionEval> Evals;
	float aBelief[V3_BELIEF_DIM] = {};
	const bool OkEval = pModel->EvaluateObservationWithBelief(Observation, CandidatePlays, CandidateIsPass, Evals, aBelief);
	if(!OkEval || static_cast<int>(Evals.size()) != CandidateCount)
	{
		Decision.m_Action = CandidateActions[SafeLegalIndex()];
		Decision.m_FellBack = true;
		Decision.m_FallbackReason = EBotFallbackReason::NO_ACTION;
		return Decision;
	}
	const float *pBelief = pModel->IsV3() ? aBelief : nullptr;

	std::vector<double> NnScores(CandidateCount, 0.0);
	std::vector<int> Order(CandidateCount);
	for(int Index = 0; Index < CandidateCount; Index++)
	{
		NnScores[Index] = Evals[Index].Score();
		Order[Index] = Index;
	}
	std::stable_sort(Order.begin(), Order.end(), [&](int Left, int Right) {
		return NnScores[Left] > NnScores[Right];
	});

	auto SampleBoundedNeural = [&](double Tau, double MaxGap, int MaxTopK, uint64_t Salt) -> int {
		const double TopScore = NnScores[Order[0]];
		const bool MateNearWin = !Observation.m_RoundOpen &&
			IsTeammateSeat(Observation.m_LastPlaySeat, Observation.m_Seat, Observation.m_LandlordSeat) &&
			Observation.m_aHandCounts[Observation.m_LastPlaySeat] <= 2;

		const int TopK = std::min(CandidateCount, MaxTopK);
		std::vector<int> PoolIdx;
		std::vector<double> Weights;
		double WeightSum = 0.0;
		for(int k = 0; k < TopK; k++)
		{
			const int Idx = Order[k];
			if(k > 0 && TopScore - NnScores[Idx] > MaxGap)
				break;
			if(k > 0 && MateNearWin && !Candidates[Idx].m_Pass &&
				(Candidates[Idx].m_Shape.m_Combination == COMBO_BOMB ||
					Candidates[Idx].m_Shape.m_Combination == COMBO_ROCKET))
				continue;
			const double W = std::exp((NnScores[Idx] - TopScore) / Tau);
			PoolIdx.push_back(Idx);
			Weights.push_back(W);
			WeightSum += W;
		}
		int PickIdx = Order[0];
		if(PoolIdx.size() > 1 && WeightSum > 0.0)
		{
			CExpertPrng Rng(MixSeed(Seed, static_cast<uint64_t>(Observation.m_Seat) * 97 + Salt));
			double Target = Rng.Unit() * WeightSum;
			for(size_t i = 0; i < PoolIdx.size(); i++)
			{
				Target -= Weights[i];
				if(Target <= 0.0 || i + 1 == PoolIdx.size())
				{
					PickIdx = PoolIdx[i];
					break;
				}
			}
		}
		return PickIdx;
	};

	// ---------------------------------------------------------------------
	// Thinking Level 0 (BASIC / AI 新手): wider bounded neural softmax sampling.
	// ---------------------------------------------------------------------
	if(Level == EBotLevel::BASIC)
	{
		const int PickIdx = SampleBoundedNeural(0.24, 0.55, 8, 0xB451CULL);
		return FinishNeural(PickIdx, NnScores[PickIdx], 1, 1, 1, 0, false);
	}

	// ---------------------------------------------------------------------
	// Thinking Level 1 (ADVANCED) & Thinking Level 2 (EXPERT)
	// ---------------------------------------------------------------------
	const bool IsExpert = Level == EBotLevel::EXPERT;
	int BestIdx = IsExpert ? Order[0] : SampleBoundedNeural(0.085, 0.16, 4, 0xAD0A9CEDULL);
	double BestScore = NnScores[BestIdx];
	int SearchNodes = 1;
	int SearchSims = 1;
	int WorldsUsed = 1;
	int RejectedWorlds = 0;
	bool SolvedExactOverlay = false;

	const int RevealedExactMax = IsExpert ? 20 : 8;
	const int UnrevealedExactMax = IsExpert ? 13 : 0;
	const int RevealedBudget = std::min(Settings.m_NodeBudget, IsExpert ? 24000 : 3000);
	const int UnrevealedBudget = std::min(Settings.m_NodeBudget, 14000);

	// Stage A: Zero-hidden-info exact endgame overlay (revealed landlord or both others public).
	const bool ActorIsFarmer = Observation.m_Seat != Observation.m_LandlordSeat;
	const bool LandlordRevealed = IsSeatPublic(Observation, Observation.m_LandlordSeat);
	const int OtherA = (Observation.m_Seat + 1) % Observation.m_SeatCount;
	const int OtherB = (Observation.m_Seat + 2) % Observation.m_SeatCount;
	const bool BothOthersPublic = IsSeatPublic(Observation, OtherA) && IsSeatPublic(Observation, OtherB);
	if(Observation.m_SeatCount == 3 && TotalRem <= RevealedExactMax && ((ActorIsFarmer && LandlordRevealed) || BothOthersPublic))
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
			CExactSolver OverlaySolver(SearchNodes, RevealedBudget, IsExpert ? 32768 : 8192);
			const CSimPosition BasePos = MakeSimPositionExpert(Observation, ExactWorld);
			for(int Idx : Order)
			{
				if(SearchNodes >= RevealedBudget)
					break;
				CSimPosition Child = BasePos;
				ApplySimMove(Child, Observation.m_Seat, Candidates[Idx]);
				const int LandlordVal = OverlaySolver.Solve(Child, RevealedBudget, RevealedExactMax);
				if(LandlordVal == UNKNOWN)
					continue;
				const int ActorVal = ActorIsFarmer ? -LandlordVal : LandlordVal;
				SearchSims++;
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

	// Stage B (EXPERT Thinking Level 2): Unrevealed endgame exact Alpha-Beta
	// across belief-weighted sampled worlds driven by DDZNetV3's 108-dim belief head.
	if(IsExpert && !SolvedExactOverlay && TotalRem <= UnrevealedExactMax && Settings.m_NodeBudget >= 400)
	{
		CBotSearchSettings SmallSettings = Settings;
		SmallSettings.m_Worlds = std::min(Settings.m_Worlds, 12);
		std::vector<CWorld> SmallWorlds;
		int SmallRejected = 0;
		if(SampleBeliefWorlds(Observation, SmallSettings, Seed, pBelief, SmallWorlds, SmallRejected) && !SmallWorlds.empty())
		{
			WorldsUsed = static_cast<int>(SmallWorlds.size());
			RejectedWorlds = SmallRejected;
			const int K = std::min(CandidateCount, 6);
			std::vector<double> ExactWeightSum(K, 0.0);
			std::vector<double> ExactSum(K, 0.0);
			int FullSolvedWorlds = 0;
			CExactSolver WorldSolver(SearchNodes, UnrevealedBudget, 16384);
			for(const CWorld &World : SmallWorlds)
			{
				const double W = WorldWeight(World);
				const CSimPosition BasePos = MakeSimPositionExpert(Observation, World);
				bool WorldAllSolved = true;
				std::vector<int> WorldVals(K, 0);
				for(int c = 0; c < K; c++)
				{
					if(SearchNodes >= UnrevealedBudget)
					{
						WorldAllSolved = false;
						break;
					}
					const int Idx = Order[c];
					CSimPosition Child = BasePos;
					ApplySimMove(Child, Observation.m_Seat, Candidates[Idx]);
					const int LandlordVal = WorldSolver.Solve(Child, UnrevealedBudget, UnrevealedExactMax);
					if(LandlordVal == UNKNOWN)
					{
						WorldAllSolved = false;
						break;
					}
					const int ActorVal = ActorIsFarmer ? -LandlordVal : LandlordVal;
					WorldVals[c] = ActorVal;
					SearchSims++;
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
			const int MinSolved = std::min(4, static_cast<int>(SmallWorlds.size()));
			if(FullSolvedWorlds >= MinSolved)
			{
				int BlendBestIdx = BestIdx;
				double BlendBestScore = -1e18;
				const double ExactAlpha = 0.80;
				for(int c = 0; c < K; c++)
				{
					if(ExactWeightSum[c] <= 0.0)
						continue;
					const double ExactMean = ExactSum[c] / ExactWeightSum[c];
					const double Blend = ExactAlpha * ExactMean + (1.0 - ExactAlpha) * NnScores[Order[c]];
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
					SolvedExactOverlay = true;
				}
			}
		}
	}

	return FinishNeural(BestIdx, BestScore, SearchNodes, SearchSims, WorldsUsed, RejectedWorlds, true);
}

CBotDecision ChooseExpertAction(const CBotObservation &Observation, const CBotSearchSettings &Settings,
	uint64_t Seed)
{
	return ChooseNeuralPlayAction(Observation, EBotLevel::EXPERT, Settings, Seed);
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

	const bool ActorLandlord = Query.m_ActingSeat == Query.m_LandlordSeat;
	int Nodes = 0;
	const int MaxCards = std::max(12, TotalCards(Position));
	CExactSolver Solver(Nodes, std::max(1, NodeLimit));
	const int LandlordValue = Solver.Solve(Position, NodeLimit, MaxCards);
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
		if(LandlordValue == UNKNOWN || Nodes >= NodeLimit)
		{
			Root.m_Value = UNKNOWN;
			Result.m_aRoots.push_back(Root);
			continue;
		}
		CSimPosition Child = Position;
		ApplySimMove(Child, Query.m_ActingSeat, Move);
		const int ChildLandlord = Solver.Solve(Child, NodeLimit, MaxCards);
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
	if(!SampleBeliefWorlds(Observation, Settings, Seed, nullptr, Worlds, Rejected))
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
