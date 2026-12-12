#include "cards.h"

#include <base/str.h>

#include <algorithm>
#include <cstring>

namespace doudizhu
{
const CCardList &StandardDeck()
{
	static const CCardList s_Deck = [] {
		CCardList Deck;
		Deck.reserve(DECK_SIZE);
		for(int Rank = RANK_THREE; Rank <= RANK_ACE; Rank++)
		{
			for(int Suit = SUIT_SPADES; Suit <= SUIT_DIAMONDS; Suit++)
				Deck.push_back({(uint8_t)Rank, (uint8_t)Suit});
		}
		Deck.push_back({RANK_TWO, SUIT_SPADES});
		Deck.push_back({RANK_TWO, SUIT_HEARTS});
		Deck.push_back({RANK_TWO, SUIT_CLUBS});
		Deck.push_back({RANK_TWO, SUIT_DIAMONDS});
		Deck.push_back({RANK_BLACK_JOKER, SUIT_JOKER});
		Deck.push_back({RANK_RED_JOKER, SUIT_JOKER});
		return Deck;
	}();
	return s_Deck;
}

const char *RankName(int Rank)
{
	static const char *s_apNames[RANK_COUNT] = {
		"3", "4", "5", "6", "7", "8", "9", "10", "J", "Q", "K", "A", "2", "BJ", "RJ"};
	if(Rank < 0 || Rank >= RANK_COUNT)
		return "?";
	return s_apNames[Rank];
}

const char *SuitName(int Suit)
{
	switch(Suit)
	{
	case SUIT_SPADES: return "S";
	case SUIT_HEARTS: return "H";
	case SUIT_CLUBS: return "C";
	case SUIT_DIAMONDS: return "D";
	case SUIT_JOKER: return "";
	default: return "?";
	}
}

void FormatCard(const CCard &Card, char *pBuffer, size_t BufferSize)
{
	str_format(pBuffer, BufferSize, "%s%s", RankName(Card.m_Rank), SuitName(Card.m_Suit));
}

void FormatCards(const CCardList &Cards, char *pBuffer, size_t BufferSize)
{
	pBuffer[0] = '\0';
	for(size_t Index = 0; Index < Cards.size(); Index++)
	{
		char aCard[16];
		FormatCard(Cards[Index], aCard, sizeof(aCard));
		str_append(pBuffer, aCard, BufferSize);
		if(Index + 1 < Cards.size())
			str_append(pBuffer, " ", BufferSize);
	}
}

void FormatSkinName(const CCard &Card, char *pBuffer, size_t BufferSize)
{
	// Jokers have no suit. The suffix keeps every skin name unique and within
	// the 24 byte client skin name limit (MAX_SKIN_LENGTH).
	if(Card.m_Rank == RANK_BLACK_JOKER)
	{
		str_copy(pBuffer, "ddz1_jb", BufferSize);
		return;
	}
	if(Card.m_Rank == RANK_RED_JOKER)
	{
		str_copy(pBuffer, "ddz1_jr", BufferSize);
		return;
	}

	static const char *s_apRankSuffix[RANK_COUNT] = {
		"3", "4", "5", "6", "7", "8", "9", "10", "j", "q", "k", "a", "2", "jb", "jr"};
	static const char *s_apSuitSuffix[SUIT_COUNT] = {"s", "h", "c", "d"};
	const char *pRank = Card.m_Rank < RANK_COUNT ? s_apRankSuffix[Card.m_Rank] : "x";
	const char *pSuit = Card.m_Suit < SUIT_COUNT ? s_apSuitSuffix[Card.m_Suit] : "x";
	str_format(pBuffer, BufferSize, "ddz1_%s%s", pRank, pSuit);
}

void SortCards(CCardList &Cards)
{
	std::sort(Cards.begin(), Cards.end(), [](const CCard &Left, const CCard &Right) {
		if(Left.m_Rank != Right.m_Rank)
			return Left.m_Rank < Right.m_Rank;
		return Left.m_Suit < Right.m_Suit;
	});
}

bool IsSubsetOfDeck(const CCardList &Cards)
{
	// A card is identified by rank and suit together. Two entries with the same
	// rank and suit describe the same physical card and are therefore rejected,
	// which also makes hand-ownership checks unambiguous.
	bool aSeen[RANK_COUNT][SUIT_COUNT + 1] = {};
	for(const CCard &Card : Cards)
	{
		if(Card.m_Rank >= RANK_COUNT)
			return false;
		if(Card.m_Rank < RANK_TWO)
		{
			if(Card.m_Suit > SUIT_DIAMONDS)
				return false;
		}
		else if(Card.m_Rank == RANK_TWO)
		{
			if(Card.m_Suit > SUIT_DIAMONDS)
				return false;
		}
		else
		{
			if(Card.m_Suit != SUIT_JOKER)
				return false;
		}

		if(aSeen[Card.m_Rank][Card.m_Suit])
			return false;
		aSeen[Card.m_Rank][Card.m_Suit] = true;
	}
	return true;
}

bool IsStandardDeck(const CCardList &Cards)
{
	if(Cards.size() != DECK_SIZE)
		return false;
	if(!IsSubsetOfDeck(Cards))
		return false;
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		const int Expected = Rank < RANK_TWO ? 4 : (Rank == RANK_TWO ? 4 : 1);
		if(CountRank(Cards, Rank) != Expected)
			return false;
	}
	return true;
}

int CountRank(const CCardList &Cards, int Rank)
{
	int Count = 0;
	for(const CCard &Card : Cards)
	{
		if(Card.m_Rank == Rank)
			Count++;
	}
	return Count;
}

} // namespace doudizhu
