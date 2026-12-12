#ifndef GAME_SERVER_DOUDIZHU_RULES_H
#define GAME_SERVER_DOUDIZHU_RULES_H

#include "cards.h"

#include <cstdint>
#include <vector>

namespace doudizhu
{
// Dou Dizhu hand categories, ordered only for diagnostics. Comparison rules are
// implemented in ComparePlays and must not rely on this ordering.
enum ECombination : uint8_t
{
	COMBO_INVALID = 0,
	COMBO_SINGLE,
	COMBO_PAIR,
	COMBO_TRIO,
	COMBO_TRIO_SINGLE,
	COMBO_TRIO_PAIR,
	COMBO_STRAIGHT,
	COMBO_PAIR_STRAIGHT,
	COMBO_AIRPLANE,
	COMBO_AIRPLANE_SINGLE,
	COMBO_AIRPLANE_PAIR,
	COMBO_FOUR_TWO_SINGLES,
	COMBO_FOUR_TWO_PAIRS,
	COMBO_BOMB,
	COMBO_ROCKET,
};

struct CPlay
{
	ECombination m_Combination = COMBO_INVALID;
	// Rank of the single, pair, trio, bomb, or the highest rank of a sequence.
	int m_MainRank = -1;
	// Number of consecutive ranks in a straight, pair straight, or airplane.
	uint8_t m_SequenceLength = 0;
	// Number of wing cards per core card: 0, 1 or 2.
	uint8_t m_WingSize = 0;
	CCardList m_Cards;

	bool IsValid() const { return m_Combination != COMBO_INVALID; }
};

const char *CombinationName(ECombination Combination);

// Recognizes the strongest legal interpretation of the given cards. Returns an
// invalid play for empty input, non-subset input, or an unrecognized shape.
CPlay EvaluatePlay(const CCardList &Cards);

// Returns 1 when A beats B, 0 when they are equal, and -1 otherwise. Two plays
// are only comparable when they share a category, sequence length, wing size
// and card count, except for bombs and rockets.
int ComparePlays(const CPlay &A, const CPlay &B);
bool CanFollow(const CPlay &Candidate, const CPlay &Previous);

// Generates deterministic legal responses, lowest first, without duplicates.
// An invalid Previous produces all legal opening plays.
std::vector<CPlay> LegalResponses(const CCardList &Hand, const CPlay &Previous);

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_RULES_H
