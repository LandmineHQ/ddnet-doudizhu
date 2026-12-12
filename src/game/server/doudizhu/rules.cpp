#include "rules.h"

#include <algorithm>
#include <array>

namespace doudizhu
{
namespace
{
// Sequences (straights, pair straights, airplanes) may not contain 2 or jokers.
constexpr int MAX_SEQUENCE_RANK = RANK_ACE;

struct CRankCounts
{
	std::array<int, RANK_COUNT> m_aCounts = {};

	int &operator[](int Rank) { return m_aCounts[Rank]; }
	int operator[](int Rank) const { return m_aCounts[Rank]; }

	int Total() const
	{
		int Sum = 0;
		for(int Count : m_aCounts)
			Sum += Count;
		return Sum;
	}
};

CRankCounts CountCards(const CCardList &Cards)
{
	CRankCounts Counts;
	for(const CCard &Card : Cards)
	{
		if(Card.m_Rank < RANK_COUNT)
			Counts[Card.m_Rank]++;
	}
	return Counts;
}

void AddRankCards(const CCardList &Hand, int Rank, int Count, CCardList &Out)
{
	int Taken = 0;
	for(const CCard &Card : Hand)
	{
		if(Card.m_Rank == Rank && Taken < Count)
		{
			Out.push_back(Card);
			Taken++;
		}
	}
}

void AddOnePerRank(const CCardList &Hand, int FirstRank, int RankCount, CCardList &Out)
{
	for(int Rank = FirstRank; Rank < FirstRank + RankCount; Rank++)
		AddRankCards(Hand, Rank, 1, Out);
}

void AddPairsPerRank(const CCardList &Hand, int FirstRank, int RankCount, CCardList &Out)
{
	for(int Rank = FirstRank; Rank < FirstRank + RankCount; Rank++)
		AddRankCards(Hand, Rank, 2, Out);
}

void AddTriosPerRank(const CCardList &Hand, int FirstRank, int RankCount, CCardList &Out)
{
	for(int Rank = FirstRank; Rank < FirstRank + RankCount; Rank++)
		AddRankCards(Hand, Rank, 3, Out);
}

CPlay MakePlay(ECombination Combination, int MainRank, int SequenceLength, int WingSize, const CCardList &Cards)
{
	CPlay Play;
	Play.m_Combination = Combination;
	Play.m_MainRank = static_cast<int8_t>(MainRank);
	Play.m_SequenceLength = static_cast<uint8_t>(SequenceLength);
	Play.m_WingSize = static_cast<uint8_t>(WingSize);
	Play.m_Cards = Cards;
	SortCards(Play.m_Cards);
	return Play;
}

bool IsConsecutive(const std::vector<int> &Ranks)
{
	for(size_t Index = 1; Index < Ranks.size(); Index++)
	{
		if(Ranks[Index] != Ranks[Index - 1] + 1)
			return false;
	}
	return true;
}

std::vector<int> RanksWithExactCount(const CRankCounts &Counts, int ExactCount)
{
	std::vector<int> Ranks;
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		if(Counts[Rank] == ExactCount)
			Ranks.push_back(Rank);
	}
	return Ranks;
}

// True when every non-zero count equals Allowed.
bool HasOnlyCount(const CRankCounts &Counts, int Allowed)
{
	for(int Count : Counts.m_aCounts)
	{
		if(Count != 0 && Count != Allowed)
			return false;
	}
	return true;
}

// Airplane wings: with WingSize 0 the leftover must be empty; with 1 every
// leftover card must be a single, because this rule set does not allow a pair to
// be split into two wings; with 2 every leftover rank must be exactly a pair.
bool WingsMatch(const CRankCounts &Leftover, int CoreCount, int WingSize)
{
	switch(WingSize)
	{
	case 0:
		return Leftover.Total() == 0;
	case 1:
		if(Leftover.Total() != CoreCount)
			return false;
		for(int Count : Leftover.m_aCounts)
		{
			if(Count > 1)
				return false;
		}
		return true;
	case 2:
		if(Leftover.Total() != CoreCount * 2)
			return false;
		return HasOnlyCount(Leftover, 2);
	default:
		return false;
	}
}

// Tries every consecutive trio core of length >= 2, highest core first, so the
// interpretation is deterministic when a hand can be split in several ways.
bool TryAirplane(const CCardList &Cards, const CRankCounts &Counts, CPlay &Out)
{
	for(int Length = 6; Length >= 2; Length--)
	{
		for(int Start = MAX_SEQUENCE_RANK - Length + 1; Start >= RANK_THREE; Start--)
		{
			bool AllTrios = true;
			for(int Rank = Start; Rank < Start + Length; Rank++)
			{
				if(Counts[Rank] < 3)
				{
					AllTrios = false;
					break;
				}
			}
			if(!AllTrios)
				continue;

			CRankCounts Leftover = Counts;
			for(int Rank = Start; Rank < Start + Length; Rank++)
				Leftover[Rank] -= 3;

			const int MainRank = Start + Length - 1;
			for(int WingSize = 0; WingSize <= 2; WingSize++)
			{
				if(!WingsMatch(Leftover, Length, WingSize))
					continue;
				const ECombination Combination = WingSize == 0 ? COMBO_AIRPLANE : (WingSize == 1 ? COMBO_AIRPLANE_SINGLE : COMBO_AIRPLANE_PAIR);
				Out = MakePlay(Combination, MainRank, Length, WingSize, Cards);
				return true;
			}
		}
	}
	return false;
}

} // namespace

const char *CombinationName(ECombination Combination)
{
	switch(Combination)
	{
	case COMBO_SINGLE: return "single";
	case COMBO_PAIR: return "pair";
	case COMBO_TRIO: return "trio";
	case COMBO_TRIO_SINGLE: return "trio+single";
	case COMBO_TRIO_PAIR: return "trio+pair";
	case COMBO_STRAIGHT: return "straight";
	case COMBO_PAIR_STRAIGHT: return "pair straight";
	case COMBO_AIRPLANE: return "airplane";
	case COMBO_AIRPLANE_SINGLE: return "airplane+singles";
	case COMBO_AIRPLANE_PAIR: return "airplane+pairs";
	case COMBO_FOUR_TWO_SINGLES: return "four+two singles";
	case COMBO_FOUR_TWO_PAIRS: return "four+two pairs";
	case COMBO_BOMB: return "bomb";
	case COMBO_ROCKET: return "rocket";
	default: return "invalid";
	}
}

CPlay EvaluatePlay(const CCardList &Cards)
{
	CPlay Play;
	if(Cards.empty() || Cards.size() > MAX_HAND_CARDS)
		return Play;
	if(!IsSubsetOfDeck(Cards))
		return Play;

	const CRankCounts Counts = CountCards(Cards);
	const int Total = static_cast<int>(Cards.size());

	// Rocket first: it is the only play that beats everything.
	if(Total == 2 && Counts[RANK_BLACK_JOKER] == 1 && Counts[RANK_RED_JOKER] == 1)
		return MakePlay(COMBO_ROCKET, RANK_RED_JOKER, 0, 0, Cards);

	// Bomb: exactly four of one rank.
	if(Total == 4)
	{
		const std::vector<int> Quads = RanksWithExactCount(Counts, 4);
		if(Quads.size() == 1)
			return MakePlay(COMBO_BOMB, Quads[0], 0, 0, Cards);
	}

	if(Total == 1)
	{
		const std::vector<int> Singles = RanksWithExactCount(Counts, 1);
		if(Singles.size() == 1)
			return MakePlay(COMBO_SINGLE, Singles[0], 0, 0, Cards);
	}

	if(Total == 2)
	{
		const std::vector<int> Pairs = RanksWithExactCount(Counts, 2);
		if(Pairs.size() == 1)
			return MakePlay(COMBO_PAIR, Pairs[0], 0, 0, Cards);
	}

	if(Total == 3)
	{
		const std::vector<int> Trios = RanksWithExactCount(Counts, 3);
		if(Trios.size() == 1)
			return MakePlay(COMBO_TRIO, Trios[0], 0, 0, Cards);
	}

	if(Total == 4)
	{
		const std::vector<int> Trios = RanksWithExactCount(Counts, 3);
		if(Trios.size() == 1)
			return MakePlay(COMBO_TRIO_SINGLE, Trios[0], 0, 1, Cards);
	}

	if(Total == 5)
	{
		const std::vector<int> Trios = RanksWithExactCount(Counts, 3);
		for(int Trio : Trios)
		{
			CRankCounts Leftover = Counts;
			Leftover[Trio] = 0;
			if(RanksWithExactCount(Leftover, 2).size() == 1)
				return MakePlay(COMBO_TRIO_PAIR, Trio, 0, 2, Cards);
		}
	}

	// Straight: five or more consecutive distinct ranks, never including 2 or
	// jokers because those ranks exceed MAX_SEQUENCE_RANK.
	if(Total >= 5)
	{
		bool AllSingles = true;
		std::vector<int> Ranks;
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		{
			if(Counts[Rank] == 1)
				Ranks.push_back(Rank);
			else if(Counts[Rank] != 0)
				AllSingles = false;
		}
		if(AllSingles && static_cast<int>(Ranks.size()) == Total && Ranks.size() >= 5 &&
			Ranks.back() <= MAX_SEQUENCE_RANK && IsConsecutive(Ranks))
			return MakePlay(COMBO_STRAIGHT, Ranks.back(), static_cast<int>(Ranks.size()), 0, Cards);
	}

	// Pair straight: three or more consecutive pairs.
	if(Total >= 6 && Total % 2 == 0)
	{
		bool AllPairs = true;
		std::vector<int> Ranks;
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		{
			if(Counts[Rank] == 2)
				Ranks.push_back(Rank);
			else if(Counts[Rank] != 0)
				AllPairs = false;
		}
		if(AllPairs && static_cast<int>(Ranks.size()) * 2 == Total && Ranks.size() >= 3 &&
			Ranks.back() <= MAX_SEQUENCE_RANK && IsConsecutive(Ranks))
			return MakePlay(COMBO_PAIR_STRAIGHT, Ranks.back(), static_cast<int>(Ranks.size()), 2, Cards);
	}

	// Four with two singles, or four with two pairs.
	for(int Quad : RanksWithExactCount(Counts, 4))
	{
		CRankCounts Leftover = Counts;
		Leftover[Quad] = 0;
		if(Total == 6 && Leftover.Total() == 2 && HasOnlyCount(Leftover, 1))
			return MakePlay(COMBO_FOUR_TWO_SINGLES, Quad, 0, 1, Cards);
		if(Total == 8 && Leftover.Total() == 4 && HasOnlyCount(Leftover, 2))
			return MakePlay(COMBO_FOUR_TWO_PAIRS, Quad, 0, 2, Cards);
	}

	// Airplane variants are the most expensive check, so they run last.
	CPlay Airplane;
	if(TryAirplane(Cards, Counts, Airplane))
		return Airplane;

	return Play;
}

int ComparePlays(const CPlay &A, const CPlay &B)
{
	if(!A.IsValid() || !B.IsValid())
		return -1;

	const bool ARocket = A.m_Combination == COMBO_ROCKET;
	const bool BRocket = B.m_Combination == COMBO_ROCKET;
	if(ARocket || BRocket)
	{
		if(ARocket && BRocket)
			return 0;
		return ARocket ? 1 : -1;
	}

	const bool ABomb = A.m_Combination == COMBO_BOMB;
	const bool BBomb = B.m_Combination == COMBO_BOMB;
	if(ABomb || BBomb)
	{
		if(ABomb && BBomb)
			return A.m_MainRank == B.m_MainRank ? 0 : (A.m_MainRank > B.m_MainRank ? 1 : -1);
		return ABomb ? 1 : -1;
	}

	if(A.m_Combination != B.m_Combination)
		return -1;
	if(A.m_SequenceLength != B.m_SequenceLength)
		return -1;
	if(A.m_WingSize != B.m_WingSize)
		return -1;
	if(A.m_Cards.size() != B.m_Cards.size())
		return -1;
	if(A.m_MainRank == B.m_MainRank)
		return 0;
	return A.m_MainRank > B.m_MainRank ? 1 : -1;
}

bool CanFollow(const CPlay &Candidate, const CPlay &Previous)
{
	if(!Candidate.IsValid())
		return false;
	if(!Previous.IsValid())
		return true;
	return ComparePlays(Candidate, Previous) > 0;
}

namespace
{
class CCandidateBuilder
{
public:
	CCandidateBuilder(const CCardList &Hand, const CRankCounts &Counts, std::vector<CCardList> &Candidates) :
		m_Hand(Hand), m_Counts(Counts), m_Candidates(Candidates)
	{
	}

	void Build()
	{
		BuildBasic();
		BuildBombs();
		BuildFourWithWings();
		BuildSequences();
		BuildAirplanes();
	}

private:
	const CCardList &m_Hand;
	const CRankCounts &m_Counts;
	std::vector<CCardList> &m_Candidates;

	void Add(const CCardList &Cards) { m_Candidates.push_back(Cards); }

	void BuildBasic()
	{
		// Singles, pairs and trios.
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		{
			for(int Count = 1; Count <= std::min(m_Counts[Rank], 3); Count++)
			{
				CCardList Cards;
				AddRankCards(m_Hand, Rank, Count, Cards);
				Add(Cards);
			}
		}

		// Trio with a single or with a pair.
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		{
			if(m_Counts[Rank] < 3)
				continue;
			for(int Other = 0; Other < RANK_COUNT; Other++)
			{
				if(Other == Rank)
					continue;
				if(m_Counts[Other] >= 1)
				{
					CCardList Cards;
					AddRankCards(m_Hand, Rank, 3, Cards);
					AddRankCards(m_Hand, Other, 1, Cards);
					Add(Cards);
				}
				if(m_Counts[Other] >= 2)
				{
					CCardList Cards;
					AddRankCards(m_Hand, Rank, 3, Cards);
					AddRankCards(m_Hand, Other, 2, Cards);
					Add(Cards);
				}
			}
		}
	}

	void BuildBombs()
	{
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		{
			if(m_Counts[Rank] >= 4)
			{
				CCardList Cards;
				AddRankCards(m_Hand, Rank, 4, Cards);
				Add(Cards);
			}
		}

		if(m_Counts[RANK_BLACK_JOKER] >= 1 && m_Counts[RANK_RED_JOKER] >= 1)
		{
			CCardList Cards;
			AddRankCards(m_Hand, RANK_BLACK_JOKER, 1, Cards);
			AddRankCards(m_Hand, RANK_RED_JOKER, 1, Cards);
			Add(Cards);
		}
	}

	void BuildFourWithWings()
	{
		// Four with two distinct single ranks, allowing a pair to serve as both
		// singles because both cards are physically in hand.
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		{
			if(m_Counts[Rank] < 4)
				continue;
			for(int First = 0; First < RANK_COUNT; First++)
			{
				if(First == Rank || m_Counts[First] < 1)
					continue;
				for(int Second = First; Second < RANK_COUNT; Second++)
				{
					if(Second == Rank || m_Counts[Second] < 1)
						continue;
					if(Second == First && m_Counts[First] < 2)
						continue;
					CCardList Cards;
					AddRankCards(m_Hand, Rank, 4, Cards);
					AddRankCards(m_Hand, First, 1, Cards);
					AddRankCards(m_Hand, Second, 1, Cards);
					Add(Cards);
				}
			}
		}

		// Four with two pairs.
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		{
			if(m_Counts[Rank] < 4)
				continue;
			for(int First = 0; First < RANK_COUNT; First++)
			{
				if(First == Rank || m_Counts[First] < 2)
					continue;
				for(int Second = First; Second < RANK_COUNT; Second++)
				{
					if(Second == Rank || m_Counts[Second] < 2)
						continue;
					if(Second == First && m_Counts[First] < 4)
						continue;
					CCardList Cards;
					AddRankCards(m_Hand, Rank, 4, Cards);
					AddRankCards(m_Hand, First, 2, Cards);
					AddRankCards(m_Hand, Second, 2, Cards);
					Add(Cards);
				}
			}
		}
	}

	void BuildSequences()
	{
		// Straights of every length starting at every valid rank.
		for(int Start = RANK_THREE; Start <= MAX_SEQUENCE_RANK; Start++)
		{
			for(int Length = 5; Start + Length - 1 <= MAX_SEQUENCE_RANK; Length++)
			{
				bool Usable = true;
				for(int Rank = Start; Rank < Start + Length; Rank++)
				{
					if(m_Counts[Rank] < 1)
					{
						Usable = false;
						break;
					}
				}
				if(!Usable)
					break;
				CCardList Cards;
				AddOnePerRank(m_Hand, Start, Length, Cards);
				Add(Cards);
			}
		}

		// Pair straights.
		for(int Start = RANK_THREE; Start <= MAX_SEQUENCE_RANK; Start++)
		{
			for(int Length = 3; Start + Length - 1 <= MAX_SEQUENCE_RANK; Length++)
			{
				bool Usable = true;
				for(int Rank = Start; Rank < Start + Length; Rank++)
				{
					if(m_Counts[Rank] < 2)
					{
						Usable = false;
						break;
					}
				}
				if(!Usable)
					break;
				CCardList Cards;
				AddPairsPerRank(m_Hand, Start, Length, Cards);
				Add(Cards);
			}
		}
	}

	void BuildAirplanes()
	{
		for(int Start = RANK_THREE; Start <= MAX_SEQUENCE_RANK; Start++)
		{
			for(int Length = 2; Start + Length - 1 <= MAX_SEQUENCE_RANK; Length++)
			{
				bool Usable = true;
				for(int Rank = Start; Rank < Start + Length; Rank++)
				{
					if(m_Counts[Rank] < 3)
					{
						Usable = false;
						break;
					}
				}
				if(!Usable)
					break;

				CCardList Core;
				AddTriosPerRank(m_Hand, Start, Length, Core);
				Add(Core);

				// The full wing search is left to EvaluatePlay, which already
				// rejects shapes whose wings do not match exactly. Only single
				// and pair wings are generated here.
				for(int Other = 0; Other < RANK_COUNT; Other++)
				{
					if(Other >= Start && Other < Start + Length)
						continue;
					if(m_Counts[Other] >= 1)
					{
						CCardList Cards = Core;
						AddRankCards(m_Hand, Other, 1, Cards);
						Add(Cards);
					}
					if(m_Counts[Other] >= 2)
					{
						CCardList Cards = Core;
						AddRankCards(m_Hand, Other, 2, Cards);
						Add(Cards);
					}
				}
			}
		}
	}
};
} // namespace

std::vector<CPlay> LegalResponses(const CCardList &Hand, const CPlay &Previous)
{
	std::vector<CPlay> Responses;
	if(Hand.empty() || !IsSubsetOfDeck(Hand))
		return Responses;

	const CRankCounts Counts = CountCards(Hand);
	std::vector<CCardList> Candidates;
	CCandidateBuilder Builder(Hand, Counts, Candidates);
	Builder.Build();

	for(const CCardList &Cards : Candidates)
	{
		const CPlay Play = EvaluatePlay(Cards);
		if(!CanFollow(Play, Previous))
			continue;
		Responses.push_back(Play);
	}

	std::sort(Responses.begin(), Responses.end(), [](const CPlay &Left, const CPlay &Right) {
		const int LeftPower = Left.m_Combination == COMBO_ROCKET ? 2 : (Left.m_Combination == COMBO_BOMB ? 1 : 0);
		const int RightPower = Right.m_Combination == COMBO_ROCKET ? 2 : (Right.m_Combination == COMBO_BOMB ? 1 : 0);
		if(LeftPower != RightPower)
			return LeftPower < RightPower;
		if(Left.m_Cards.size() != Right.m_Cards.size())
			return Left.m_Cards.size() < Right.m_Cards.size();
		if(Left.m_MainRank != Right.m_MainRank)
			return Left.m_MainRank < Right.m_MainRank;
		return Left.m_Combination < Right.m_Combination;
	});

	Responses.erase(std::unique(Responses.begin(), Responses.end(), [](const CPlay &Left, const CPlay &Right) {
		if(Left.m_Combination != Right.m_Combination || Left.m_MainRank != Right.m_MainRank ||
			Left.m_SequenceLength != Right.m_SequenceLength || Left.m_Cards.size() != Right.m_Cards.size())
			return false;
		for(size_t Index = 0; Index < Left.m_Cards.size(); Index++)
		{
			if(Left.m_Cards[Index].m_Rank != Right.m_Cards[Index].m_Rank)
				return false;
		}
		return true;
	}), Responses.end());

	return Responses;
}

} // namespace doudizhu
