#ifndef GAME_SERVER_DOUDIZHU_CARDS_H
#define GAME_SERVER_DOUDIZHU_CARDS_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace doudizhu
{
constexpr int DECK_SIZE = 54;
constexpr int RANK_COUNT = 15;
constexpr int SUIT_COUNT = 4;
constexpr int MAX_SEATS = 4;
constexpr int MAX_HAND_CARDS = 20;

// Rank order follows Dou Dizhu strength, not the numeric face value.
enum ERank : uint8_t
{
	RANK_THREE = 0,
	RANK_FOUR,
	RANK_FIVE,
	RANK_SIX,
	RANK_SEVEN,
	RANK_EIGHT,
	RANK_NINE,
	RANK_TEN,
	RANK_JACK,
	RANK_QUEEN,
	RANK_KING,
	RANK_ACE,
	RANK_TWO,
	RANK_BLACK_JOKER,
	RANK_RED_JOKER,
};

enum ESuit : uint8_t
{
	SUIT_SPADES = 0,
	SUIT_HEARTS,
	SUIT_CLUBS,
	SUIT_DIAMONDS,
	SUIT_JOKER,
};

// A card is identified by its rank and suit. Jokers use SUIT_JOKER.
struct CCard
{
	uint8_t m_Rank;
	uint8_t m_Suit;

	bool operator==(const CCard &Other) const = default;
};

using CCardList = std::vector<CCard>;

// The canonical 54 card deck in a fixed order.
const CCardList &StandardDeck();

const char *RankName(int Rank);
const char *SuitName(int Suit);
// Human readable card, for example "10H" or "BJ".
void FormatCard(const CCard &Card, char *pBuffer, size_t BufferSize);
void FormatCards(const CCardList &Cards, char *pBuffer, size_t BufferSize);
// Skin name used to present the card face, for example "ddz1_10h".
void FormatSkinName(const CCard &Card, char *pBuffer, size_t BufferSize);

// Sorts by rank strength and then by suit, giving a stable hand order.
void SortCards(CCardList &Cards);

bool IsStandardDeck(const CCardList &Cards);
// True when every card appears at most as often as in a standard deck.
bool IsSubsetOfDeck(const CCardList &Cards);
int CountRank(const CCardList &Cards, int Rank);

// Unbiased Fisher-Yates shuffle. TNextBits must return uniformly distributed
// 32-bit values. Returns false for an invalid deck or a random source that
// cannot produce a usable value.
template<typename TNextBits>
bool ShuffleDeck(CCardList &Cards, TNextBits NextBits)
{
	if(!IsStandardDeck(Cards))
		return false;
	for(size_t Index = Cards.size() - 1; Index > 0; --Index)
	{
		const uint32_t Bound = static_cast<uint32_t>(Index + 1);
		const uint64_t Limit = (uint64_t(1) << 32) - ((uint64_t(1) << 32) % Bound);
		uint32_t Value = 0;
		int Attempts = 0;
		do
		{
			if(++Attempts > 1024)
				return false;
			Value = static_cast<uint32_t>(NextBits());
		} while(Value >= Limit);

		const size_t Other = static_cast<size_t>(Value % Bound);
		const CCard Temp = Cards[Index];
		Cards[Index] = Cards[Other];
		Cards[Other] = Temp;
	}
	return true;
}

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_CARDS_H
