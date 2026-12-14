#ifndef GAME_SERVER_DOUDIZHU_DISPLAY_H
#define GAME_SERVER_DOUDIZHU_DISPLAY_H

#include "cards.h"
#include "localization.h"
#include "presentation.h"
#include "regions.h"
#include "rules.h"
#include "session.h"

#include <base/vmath.h>

namespace doudizhu
{
// Ready hearts are shown beside a seat while the table is still in LOBBY. The
// offset sits above the seat's right shoulder, clear of the avatar body, the AI
// switch above the seat and the card fan below it.
constexpr float READY_HEART_OFFSET_X = 48.0f;
constexpr float READY_HEART_OFFSET_Y = -52.0f;

// Position of a seat's ready heart in the viewer-relative table frame. A
// seated viewer sees its own seat at relative 0 and the two opponents at 1/2,
// while a spectator (-1) sees the authoritative seats directly.
vec2 ReadyHeartPosition(int ViewerSeat, int Seat, int SeatCount);
// Position of a seat's ready heart on the lobby thumbnail table.
vec2 ReadyHeartPositionLobby(int Seat);
// World position of a ready heart in one region. Only TABLE and LOBBY have
// ready hearts; any other region returns the zero vector.
vec2 ReadyHeartWorldPosition(ERegion Region, int ViewerSeat, int Seat, int SeatCount);

struct CReadyHeartState
{
	int m_SeatCount = 0;
	bool m_aReady[MAX_SEATS] = {false, false, false, false};
};

// Hearts exist only during the preparation phase (LOBBY). AI seats already
// have m_Ready set by SetBot, so they appear here with no separate path.
CReadyHeartState ReadyHeartStateForSession(const CTableSession &Session);

const char *CombinationText(ELanguage Language, ECombination Combination);

void FormatReadyNotice(const char *pName, int Seat, ELanguage Language, char *pOut, int OutSize);

// True for events whose notice announces the current multiplier: bids, robs,
// reveals, personal farmer doubles and the two bomb-class plays.
bool NoticeUsesMultiplier(const CActionRecord &Record);

// Formats one applied table action in the receiver's language. Multiplier
// notices read the public pot multiplier after the action; a farmer's DOUBLE
// states explicitly that only that farmer's own stake is doubled. Non-notice
// actions produce an empty string.
void FormatTableEventNotice(const CActionRecord &Record, const char *pName, int Multiplier, ELanguage Language,
	char *pOut, int OutSize);

// Public multiplier for display. During BIDDING CurrentMultiplier() is still
// the pre-bid base while HighestBid() already holds the accepted bid, so the
// display value folds the highest bid in there (clamped to the configured cap).
int SessionDisplayMultiplier(const CTableSession &Session);

// Cursor into the public action history used by the table notice pass. It is
// deliberately independent from the audio cursor. `Settle()` increments the
// hand index before the history of the settled hand is cleared, so a naive
// "reset on hand change" rule would replay the whole hand when it settles.
struct CNoticeCursor
{
	int m_HandIndex = -1;
	int m_ActionCount = 0;
};

// One notice scan step. [m_Begin, m_End) is the slice of the public history
// that has not been announced yet; the Next fields are the cursor for the next
// tick.
struct CNoticeScan
{
	int m_Begin = 0;
	int m_End = 0;
	int m_NextHandIndex = -1;
	int m_NextActionCount = 0;
};

// Decides which actions one notice pass has to announce without replaying a
// settled hand and without dropping the actions of a new hand. History empty
// resyncs the cursor; same hand (or a shorter history of the same hand, a
// redeal) scans the unannounced slice; the settlement hand index bump scans
// only the tail of the just-settled hand; any other cross-hand jump syncs to
// the end so stale history is never replayed.
CNoticeScan ScanNoticeActions(const CNoticeCursor &Cursor, int HandIndex, ESessionState State, int HistorySize);

} // namespace doudizhu

#endif
