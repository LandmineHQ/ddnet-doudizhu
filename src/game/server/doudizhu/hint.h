#ifndef GAME_SERVER_DOUDIZHU_HINT_H
#define GAME_SERVER_DOUDIZHU_HINT_H

#include <game/server/doudizhu/cards.h>

namespace doudizhu {

// Turns one suggested play into the selection state of the hand. A hint only
// picks cards; the player still presses Play, so nothing here touches the
// session or sends anything.
//
// `Hand` is the hand in its display order, which is the order the selection array
// uses. `Play` is the card list of one legal play. Every card of the play is
// matched to at most one index of the hand, so a pair selects two different
// cards even when the hand holds the same rank twice. The whole array is
// cleared first: a hint replaces the current selection instead of adding to it.
//
// Returns false when the play is not a subset of the hand, in which case the
// selection must be ignored by the caller and the count stays 0. `pSelected` has
// to hold `HandLimit` entries, not just one per current hand card: a seat keeps
// its selection array across hands, so entries beyond the current hand are
// cleared as well.
bool HintSelection(const CCardList &Hand, const CCardList &Play, bool *pSelected, int HandLimit, int *pSelectedCount);

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_HINT_H
