#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/hint.h>
#include <game/server/doudizhu/rules.h>

#include <gtest/gtest.h>

#include <vector>

using namespace doudizhu;

// The hint only changes which cards are selected. These cases pin down the
// mapping from a legal play back to hand indices, because a wrong mapping would
// select different cards than the hint announced.

namespace
{
CCard Card(int Rank, int Suit)
{
	CCard Result;
	Result.m_Rank = static_cast<uint8_t>(Rank);
	Result.m_Suit = static_cast<uint8_t>(Suit);
	return Result;
}

std::vector<bool> Select(const CCardList &Hand, const CCardList &Play, bool *pOk = nullptr, int *pCount = nullptr)
{
	bool aSelected[MAX_HAND_CARDS] = {};
	int Count = 0;
	const bool Ok = HintSelection(Hand, Play, aSelected, MAX_HAND_CARDS, &Count);
	if(pOk != nullptr)
		*pOk = Ok;
	if(pCount != nullptr)
		*pCount = Count;
	return std::vector<bool>(aSelected, aSelected + Hand.size());
}
} // namespace

TEST(DouDizhuHint, SingleCardMapsToItsIndex)
{
	const CCardList Hand = {Card(3, 0), Card(5, 1), Card(9, 2)};
	bool Ok = false;
	int Count = 0;
	const std::vector<bool> Selected = Select(Hand, {Card(5, 1)}, &Ok, &Count);
	ASSERT_TRUE(Ok);
	EXPECT_EQ(Count, 1);
	EXPECT_EQ(Selected, (std::vector<bool>{false, true, false}));
}

TEST(DouDizhuHint, PairSelectsTwoDifferentCards)
{
	// Two cards of the same rank and suit cannot exist in one hand, so a pair is
	// two cards of the same rank with different suits.
	const CCardList Hand = {Card(7, 0), Card(7, 1), Card(11, 2)};
	bool Ok = false;
	int Count = 0;
	const std::vector<bool> Selected = Select(Hand, {Card(7, 1), Card(7, 0)}, &Ok, &Count);
	ASSERT_TRUE(Ok);
	EXPECT_EQ(Count, 2);
	EXPECT_EQ(Selected, (std::vector<bool>{true, true, false}));
}

TEST(DouDizhuHint, ABombSelectsEveryMatchingCard)
{
	const CCardList Hand = {Card(6, 0), Card(6, 1), Card(6, 2), Card(6, 3), Card(13, 0)};
	bool Ok = false;
	int Count = 0;
	const std::vector<bool> Selected = Select(Hand, {Card(6, 0), Card(6, 1), Card(6, 2), Card(6, 3)}, &Ok, &Count);
	ASSERT_TRUE(Ok);
	EXPECT_EQ(Count, 4);
	EXPECT_EQ(Selected, (std::vector<bool>{true, true, true, true, false}));
}

TEST(DouDizhuHint, PlayOutsideTheHandIsRejected)
{
	const CCardList Hand = {Card(3, 0), Card(4, 1)};
	bool Ok = true;
	int Count = 99;
	Select(Hand, {Card(3, 0), Card(5, 2)}, &Ok, &Count);
	EXPECT_FALSE(Ok);
	// A rejected mapping leaves no usable count, so a caller cannot act on a
	// partial selection.
	EXPECT_EQ(Count, 0);
}

TEST(DouDizhuHint, AnEmptyPlayIsRejected)
{
	const CCardList Hand = {Card(3, 0)};
	bool Ok = true;
	int Count = 99;
	Select(Hand, {}, &Ok, &Count);
	EXPECT_FALSE(Ok);
	EXPECT_EQ(Count, 0);
}

TEST(DouDizhuHint, APreviousSelectionIsCleared)
{
	// The caller keeps one selection array per seat, so a hint has to drop every
	// earlier mark instead of adding to it.
	const CCardList Hand = {Card(3, 0), Card(4, 0), Card(5, 0)};
	bool aSelected[MAX_HAND_CARDS];
	for(bool &Selected : aSelected)
		Selected = true;
	int Count = 0;
	ASSERT_TRUE(HintSelection(Hand, {Card(4, 0)}, aSelected, MAX_HAND_CARDS, &Count));
	EXPECT_EQ(Count, 1);
	EXPECT_FALSE(aSelected[0]);
	EXPECT_TRUE(aSelected[1]);
	EXPECT_FALSE(aSelected[2]);
}

TEST(DouDizhuHint, EntriesBeyondTheHandLimitStayClear)
{
	const CCardList Hand = {Card(3, 0), Card(4, 0), Card(5, 0)};
	bool aSelected[MAX_HAND_CARDS];
	for(bool &Selected : aSelected)
		Selected = true;
	int Count = 0;
	ASSERT_TRUE(HintSelection(Hand, {Card(3, 0)}, aSelected, 2, &Count));
	EXPECT_EQ(Count, 1);
	EXPECT_TRUE(aSelected[0]);
	EXPECT_FALSE(aSelected[1]);
	// The caller only owns HandLimit entries, so the function must not write past
	// them; the pre-filled mark survives as evidence that it did not.
	EXPECT_TRUE(aSelected[2]) << "an index beyond the limit is never written";
}

TEST(DouDizhuHint, APlayLongerThanTheLimitIsRejected)
{
	const CCardList Hand = {Card(3, 0), Card(4, 0)};
	bool aSelected[MAX_HAND_CARDS] = {};
	int Count = 0;
	EXPECT_FALSE(HintSelection(Hand, {Card(3, 0), Card(4, 0)}, aSelected, 1, &Count));
}

TEST(DouDizhuHint, LegalResponsesIsEmptyWhenNothingCanFollow)
{
	// The hint announces Pass instead of selecting anything, so the enumeration it
	// relies on must report no play here.
	const CCardList Hand = {Card(3, 0), Card(4, 1)};
	const CPlay Previous = EvaluatePlay({Card(5, 2)});
	ASSERT_TRUE(Previous.IsValid());
	EXPECT_TRUE(LegalResponses(Hand, Previous).empty());
}

TEST(DouDizhuHint, EveryLegalResponseMapsBackToTheHand)
{
	// A hint may pick any element of the enumeration at random, so every element
	// has to be mappable, not only the first one.
	const CCardList Hand = StandardDeck();
	CCardList Dealt(Hand.begin(), Hand.begin() + 20);
	SortCards(Dealt);
	const CPlay Previous = EvaluatePlay({Card(5, 2)});
	const std::vector<CPlay> Responses = LegalResponses(Dealt, Previous);
	ASSERT_FALSE(Responses.empty());
	for(const CPlay &Response : Responses)
	{
		bool aSelected[MAX_HAND_CARDS] = {};
		int Count = 0;
		EXPECT_TRUE(HintSelection(Dealt, Response.m_Cards, aSelected, MAX_HAND_CARDS, &Count))
			<< "play of " << Response.m_Cards.size() << " cards";
		EXPECT_EQ(Count, static_cast<int>(Response.m_Cards.size()));
	}
}
