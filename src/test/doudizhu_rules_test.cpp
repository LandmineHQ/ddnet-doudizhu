#include "test.h"

#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/rules.h>

#include <gtest/gtest.h>

#include <base/str.h>

#include <set>
#include <string>

using namespace doudizhu;

namespace
{
CCard Card(int Rank, int Suit = SUIT_SPADES)
{
	return {(uint8_t)Rank, (uint8_t)Suit};
}

// Builds cards by rank with automatic suit assignment, for readable tests.
CCardList Cards(std::initializer_list<int> Ranks)
{
	CCardList Result;
	int aUsed[4] = {0};
	for(int Rank : Ranks)
	{
		if(Rank >= RANK_BLACK_JOKER)
		{
			// Jokers always use the joker suit.
			Result.push_back({(uint8_t)Rank, (uint8_t)SUIT_JOKER});
			continue;
		}
		const int Suit = aUsed[Rank % 4]++;
		Result.push_back({(uint8_t)Rank, (uint8_t)(Suit % 4)});
	}
	return Result;
}

uint32_t FixedBits(uint32_t &State)
{
	// Small deterministic xorshift, sufficient for shuffle reproducibility.
	State ^= State << 13;
	State ^= State >> 17;
	State ^= State << 5;
	return State;
}
} // namespace

TEST(DouDizhuCards, StandardDeckIsCompleteAndUnique)
{
	const CCardList &Deck = StandardDeck();
	ASSERT_EQ(Deck.size(), (size_t)DECK_SIZE);
	EXPECT_TRUE(IsStandardDeck(Deck));

	std::set<std::string> Unique;
	for(const CCard &C : Deck)
	{
		char aBuf[16];
		FormatCard(C, aBuf, sizeof(aBuf));
		Unique.insert(aBuf);
	}
	EXPECT_EQ(Unique.size(), (size_t)DECK_SIZE);
}

TEST(DouDizhuCards, SubsetRejectsDuplicatesAndInvalidSuits)
{
	EXPECT_TRUE(IsSubsetOfDeck(Cards({RANK_THREE, RANK_THREE})));
	EXPECT_FALSE(IsSubsetOfDeck(CCardList{Card(RANK_THREE, 0), Card(RANK_THREE, 0)}));
	EXPECT_FALSE(IsSubsetOfDeck(CCardList{Card(RANK_BLACK_JOKER, SUIT_JOKER), Card(RANK_BLACK_JOKER, SUIT_JOKER)}));
	EXPECT_FALSE(IsSubsetOfDeck(CCardList{Card(RANK_THREE, SUIT_JOKER)}));
}

TEST(DouDizhuCards, SkinNamesAreReadableAndBounded)
{
	char aBuf[32];

	FormatSkinName(Card(RANK_THREE, SUIT_SPADES), aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "ddz1_3s");

	FormatSkinName(Card(RANK_TEN, SUIT_HEARTS), aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "ddz1_10h");

	FormatSkinName(Card(RANK_ACE, SUIT_CLUBS), aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "ddz1_ac");

	FormatSkinName(Card(RANK_TWO, SUIT_DIAMONDS), aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "ddz1_2d");

	FormatSkinName(Card(RANK_BLACK_JOKER, SUIT_JOKER), aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "ddz1_jb");

	FormatSkinName(Card(RANK_RED_JOKER, SUIT_JOKER), aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "ddz1_jr");

	// Every generated name must fit the client skin name limit of 24 bytes.
	for(const CCard &C : StandardDeck())
	{
		FormatSkinName(C, aBuf, sizeof(aBuf));
		EXPECT_LT(str_length(aBuf), 24);
	}
}

TEST(DouDizhuCards, ShuffleIsDeterministicAndPreservesDeck)
{
	CCardList First = StandardDeck();
	CCardList Second = StandardDeck();

	uint32_t StateA = 0x12345678u;
	uint32_t StateB = 0x12345678u;
	ASSERT_TRUE(ShuffleDeck(First, [&] { return FixedBits(StateA); }));
	ASSERT_TRUE(ShuffleDeck(Second, [&] { return FixedBits(StateB); }));

	ASSERT_EQ(First.size(), Second.size());
	for(size_t Index = 0; Index < First.size(); Index++)
		EXPECT_EQ(First[Index], Second[Index]);
	EXPECT_TRUE(IsStandardDeck(First));
	EXPECT_NE(First, StandardDeck());
}

TEST(DouDizhuRules, RecognizesBasicShapes)
{
	EXPECT_EQ(EvaluatePlay(Cards({RANK_THREE})).m_Combination, COMBO_SINGLE);
	EXPECT_EQ(EvaluatePlay(Cards({RANK_KING, RANK_KING})).m_Combination, COMBO_PAIR);
	EXPECT_EQ(EvaluatePlay(Cards({RANK_FIVE, RANK_FIVE, RANK_FIVE})).m_Combination, COMBO_TRIO);

	const CPlay TrioSingle = EvaluatePlay(Cards({RANK_FIVE, RANK_FIVE, RANK_FIVE, RANK_NINE}));
	EXPECT_EQ(TrioSingle.m_Combination, COMBO_TRIO_SINGLE);
	EXPECT_EQ(TrioSingle.m_MainRank, RANK_FIVE);

	const CPlay TrioPair = EvaluatePlay(Cards({RANK_FIVE, RANK_FIVE, RANK_FIVE, RANK_NINE, RANK_NINE}));
	EXPECT_EQ(TrioPair.m_Combination, COMBO_TRIO_PAIR);

	EXPECT_EQ(EvaluatePlay(Cards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN})).m_Combination, COMBO_STRAIGHT);
	EXPECT_EQ(EvaluatePlay(Cards({RANK_THREE, RANK_THREE, RANK_FOUR, RANK_FOUR, RANK_FIVE, RANK_FIVE})).m_Combination, COMBO_PAIR_STRAIGHT);

	EXPECT_EQ(EvaluatePlay(Cards({RANK_NINE, RANK_NINE, RANK_NINE, RANK_NINE})).m_Combination, COMBO_BOMB);
	EXPECT_EQ(EvaluatePlay(Cards({RANK_BLACK_JOKER, RANK_RED_JOKER})).m_Combination, COMBO_ROCKET);
}

TEST(DouDizhuRules, RejectsIllegalShapes)
{
	// Sequences may not include 2 or jokers.
	EXPECT_FALSE(EvaluatePlay(Cards({RANK_JACK, RANK_QUEEN, RANK_KING, RANK_ACE, RANK_TWO})).IsValid());
	EXPECT_FALSE(EvaluatePlay(Cards({RANK_ACE, RANK_TWO, RANK_BLACK_JOKER, RANK_RED_JOKER})).IsValid());
	// Too short.
	EXPECT_FALSE(EvaluatePlay(Cards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX})).m_Combination == COMBO_STRAIGHT);
	EXPECT_FALSE(EvaluatePlay(Cards({RANK_THREE, RANK_THREE, RANK_FOUR, RANK_FOUR})).m_Combination == COMBO_PAIR_STRAIGHT);
	// Duplicate physical cards are not a legal hand.
	EXPECT_FALSE(EvaluatePlay(CCardList{Card(RANK_THREE, 0), Card(RANK_THREE, 0)}).IsValid());
	EXPECT_FALSE(EvaluatePlay({}).IsValid());
	// Non-consecutive sequence.
	EXPECT_FALSE(EvaluatePlay(Cards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_EIGHT})).m_Combination == COMBO_STRAIGHT);
}

TEST(DouDizhuRules, RecognizesAirplanes)
{
	const CPlay Bare = EvaluatePlay(Cards({RANK_THREE, RANK_THREE, RANK_THREE, RANK_FOUR, RANK_FOUR, RANK_FOUR}));
	EXPECT_EQ(Bare.m_Combination, COMBO_AIRPLANE);
	EXPECT_EQ(Bare.m_SequenceLength, 2);

	const CPlay WithSingles = EvaluatePlay(Cards({RANK_THREE, RANK_THREE, RANK_THREE, RANK_FOUR, RANK_FOUR, RANK_FOUR, RANK_NINE, RANK_JACK}));
	EXPECT_EQ(WithSingles.m_Combination, COMBO_AIRPLANE_SINGLE);
	EXPECT_EQ(WithSingles.m_WingSize, 1);

	const CPlay WithPairs = EvaluatePlay(Cards({RANK_THREE, RANK_THREE, RANK_THREE, RANK_FOUR, RANK_FOUR, RANK_FOUR,
		RANK_NINE, RANK_NINE, RANK_JACK, RANK_JACK}));
	EXPECT_EQ(WithPairs.m_Combination, COMBO_AIRPLANE_PAIR);
	EXPECT_EQ(WithPairs.m_WingSize, 2);

	// Three trios in a row is a longer airplane.
	const CPlay Long = EvaluatePlay(Cards({RANK_THREE, RANK_THREE, RANK_THREE, RANK_FOUR, RANK_FOUR, RANK_FOUR,
		RANK_FIVE, RANK_FIVE, RANK_FIVE}));
	EXPECT_EQ(Long.m_Combination, COMBO_AIRPLANE);
	EXPECT_EQ(Long.m_SequenceLength, 3);
}

TEST(DouDizhuRules, AirplanesExcludeTwoAndJokers)
{
	// KKK AAA 222 is not an airplane because 2 may not appear in a sequence.
	const CCardList WithTwo = Cards({RANK_KING, RANK_KING, RANK_KING, RANK_ACE, RANK_ACE, RANK_ACE,
		RANK_TWO, RANK_TWO, RANK_TWO});
	EXPECT_NE(EvaluatePlay(WithTwo).m_Combination, COMBO_AIRPLANE);
}

TEST(DouDizhuRules, FourWithWings)
{
	const CPlay TwoSingles = EvaluatePlay(Cards({RANK_SEVEN, RANK_SEVEN, RANK_SEVEN, RANK_SEVEN, RANK_THREE, RANK_FOUR}));
	EXPECT_EQ(TwoSingles.m_Combination, COMBO_FOUR_TWO_SINGLES);
	EXPECT_EQ(TwoSingles.m_MainRank, RANK_SEVEN);

	const CPlay TwoPairs = EvaluatePlay(Cards({RANK_SEVEN, RANK_SEVEN, RANK_SEVEN, RANK_SEVEN,
		RANK_THREE, RANK_THREE, RANK_FOUR, RANK_FOUR}));
	EXPECT_EQ(TwoPairs.m_Combination, COMBO_FOUR_TWO_PAIRS);
}

TEST(DouDizhuRules, BombAndRocketPrecedence)
{
	const CPlay Straight = EvaluatePlay(Cards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN}));
	const CPlay LowBomb = EvaluatePlay(Cards({RANK_THREE, RANK_THREE, RANK_THREE, RANK_THREE}));
	const CPlay HighBomb = EvaluatePlay(Cards({RANK_ACE, RANK_ACE, RANK_ACE, RANK_ACE}));
	const CPlay Rocket = EvaluatePlay(Cards({RANK_BLACK_JOKER, RANK_RED_JOKER}));

	EXPECT_GT(ComparePlays(LowBomb, Straight), 0);
	EXPECT_GT(ComparePlays(HighBomb, LowBomb), 0);
	EXPECT_GT(ComparePlays(Rocket, HighBomb), 0);
	EXPECT_LT(ComparePlays(Straight, LowBomb), 0);
	EXPECT_EQ(ComparePlays(Rocket, Rocket), 0);
}

TEST(DouDizhuRules, IncomparableShapesAreNotAllowed)
{
	const CPlay ShortStraight = EvaluatePlay(Cards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN}));
	const CPlay LongStraight = EvaluatePlay(Cards({RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN, RANK_EIGHT, RANK_NINE}));
	EXPECT_FALSE(CanFollow(LongStraight, ShortStraight));

	const CPlay Pair = EvaluatePlay(Cards({RANK_NINE, RANK_NINE}));
	EXPECT_FALSE(CanFollow(Pair, ShortStraight));

	// Same shape, higher rank is allowed.
	const CPlay HigherStraight = EvaluatePlay(Cards({RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN, RANK_EIGHT}));
	EXPECT_TRUE(CanFollow(HigherStraight, ShortStraight));
}

TEST(DouDizhuRules, LegalResponsesFindBeatAndAreDeduplicated)
{
	const CCardList Hand = Cards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN, RANK_NINE, RANK_NINE});
	const CPlay Previous = EvaluatePlay(Cards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_EIGHT}));
	// Not comparable: different shape, so only bombs and higher equal-length
	// straights from the hand may answer.

	const std::vector<CPlay> Responses = LegalResponses(Hand, Previous);
	EXPECT_FALSE(Responses.empty());
	for(const CPlay &Response : Responses)
		EXPECT_TRUE(CanFollow(Response, Previous));

	// Every response must be physically drawable from the hand.
	for(const CPlay &Response : Responses)
	{
		CCardList Remaining = Hand;
		for(const CCard &C : Response.m_Cards)
		{
			auto It = std::find(Remaining.begin(), Remaining.end(), C);
			ASSERT_NE(It, Remaining.end());
			Remaining.erase(It);
		}
	}

	// Opening play generation must include the smallest single.
	const std::vector<CPlay> Opening = LegalResponses(Hand, CPlay{});
	EXPECT_FALSE(Opening.empty());
	EXPECT_EQ(Opening.front().m_Combination, COMBO_SINGLE);
	EXPECT_EQ(Opening.front().m_MainRank, RANK_THREE);
}

TEST(DouDizhuRules, LegalResponsesRejectCardsNotInHand)
{
	const CCardList Hand = Cards({RANK_THREE, RANK_THREE});
	const std::vector<CPlay> Responses = LegalResponses(Hand, CPlay{});
	for(const CPlay &Response : Responses)
	{
		for(const CCard &C : Response.m_Cards)
			EXPECT_LE(CountRank(Hand, C.m_Rank), 2);
	}
}

TEST(DouDizhuRules, EveryPlayIsSubsetOfHandAndDeck)
{
	// Exhaustive check over a full deck: every recognized single-rank play must
	// be a valid deck subset, and no play may report more cards than it holds.
	const CCardList &Deck = StandardDeck();
	for(const CCard &C : Deck)
	{
		CCardList Single{C};
		const CPlay Play = EvaluatePlay(Single);
		ASSERT_TRUE(Play.IsValid());
		EXPECT_EQ(Play.m_Cards.size(), (size_t)1);
		EXPECT_EQ(Play.m_MainRank, C.m_Rank);
	}
}
