#ifndef GAME_SERVER_DOUDIZHU_SESSION_H
#define GAME_SERVER_DOUDIZHU_SESSION_H

#include "cards.h"
#include "rules.h"

#include <climits>
#include <cstdint>

namespace doudizhu
{
// The rule set implemented here is a named, versioned variant. It is not
// claimed to be a universal standard: the airplane wing rules, the rob limit,
// the reveal window and the spring conditions differ between popular variants.
// Documented properties of this variant:
//   - Three seats, 17 cards each, 3 bottom cards to the landlord.
//   - One bidding round. Each seat bids once; a bid must exceed the current
//     highest bid; a bid of 3 ends bidding immediately. If nobody bids, the
//     hand is redealt.
//   - One robbing pass after bidding. Each of the other seats, in seat order
//     starting after the highest bidder, may rob once. A robber becomes the
//     landlord candidate and doubles the stake. The last robber is the
//     landlord, so at most SeatCount - 1 robs are possible.
//   - The landlord may reveal the hand once, before the first play, doubling
//     the stake.
//   - A play must beat the previous play; two consecutive passes reset the
//     round and the seat that made the last play leads again.
//   - Spring when the landlord wins and neither farmer played. Anti-spring when
//     a farmer wins and the landlord played exactly once.
constexpr const char *RULESET_NAME = "ddz-cn-classic-1";
constexpr int RULESET_VERSION = 1;

enum class ESessionState : uint8_t
{
	LOBBY = 0,
	DEALING,
	BIDDING,
	ROBBING,
	BOTTOM_REVEAL,
	REVEAL,
	PLAYING,
	SETTLING,
};

const char *SessionStateName(ESessionState State);

enum class EActionType : uint8_t
{
	READY = 0,
	BID,
	ROB,
	// Declining a rob is a distinct action so a timeout and an explicit decline
	// share the same turn-consuming path.
	DECLINE_ROB,
	REVEAL,
	DOUBLE,
	PLAY,
	PASS,
};

const char *ActionTypeName(EActionType Type);

struct CAction
{
	int m_Seat = -1;
	EActionType m_Type = EActionType::PASS;
	// Bid value for BID, otherwise unused.
	int m_Value = 0;
	// Cards for PLAY, otherwise empty.
	CCardList m_Cards;
};

struct CConfig
{
	// Only a three seat table is implemented. Two and four seat tables need
	// their own dealing counts and scoring rules and are rejected by Init.
	int m_SeatCount = 3;
	// Base score of a hand, before any multiplier. 10 is the shipped default; the
	// controller overrides it from sv_ddz_base_score so an operator can change
	// the stake without a rebuild.
	int m_BaseScore = 10;
	// Ticks allowed per phase. The server tick rate is 50 Hz. Dealing is long
	// enough to show a shuffle and a card by card deal before the first bid.
	int m_DealTicks = 75;
	// Ticks the three bottom cards are shown face up before they enter the
	// landlord's hand. Three seconds at 50 Hz gives players time to read them.
	int m_BottomRevealTicks = 3 * 50;
	int m_BidTicks = 15 * 50;
	int m_RobTicks = 10 * 50;
	int m_RevealTicks = 10 * 50;
	int m_PlayTicks = 30 * 50;
	int m_SettleTicks = 5 * 50;
	// Robbing the landlord doubles the stake per rob.
	bool m_RobEnabled = true;
	int m_RobMax = 3;
	// Revealing the landlord hand doubles the stake.
	bool m_RevealEnabled = true;
	int m_RevealMultiplier = 2;
	// A farmer doubling doubles only that farmer's own stake.
	bool m_FarmerDoubleEnabled = true;
	// Safety cap of the combined multiplier. Bomb and rob factors grow as powers
	// of two, so an absurd sequence would otherwise overflow the score. 64 is the
	// shipped default; the controller overrides it from sv_ddz_max_multiplier.
	int m_MaxMultiplier = 64;
};

// Signed saturating addition, for the per seat running total (int) and the long
// lived per player total (int64_t). Overflow in either direction clamps to the
// representable extreme instead of wrapping, so a score can never flip sign
// because it grew too large. Both overloads are required to take the same
// width: a mixed call does not compile, which is preferable to a silent
// narrowing at the call site.
inline int SaturatingAdd(int A, int B)
{
	if(B > 0 && A > INT_MAX - B)
		return INT_MAX;
	if(B < 0 && A < INT_MIN - B)
		return INT_MIN;
	return A + B;
}

inline int64_t SaturatingAdd(int64_t A, int64_t B)
{
	if(B > 0 && A > INT64_MAX - B)
		return INT64_MAX;
	if(B < 0 && A < INT64_MIN - B)
		return INT64_MIN;
	return A + B;
}


// One action that was actually applied. The list is the public record of the
// hand: every entry is a fact every seat could see, which is what a bot is
// allowed to reason from. Cards of a PLAY are public because they were placed on
// the table; cards still in a hand never appear here.
struct CActionRecord
{
	int m_Seat = -1;
	EActionType m_Type = EActionType::PASS;
	int m_Value = 0;
	CCardList m_Cards;
};

struct CSeatState
{
	int m_ClientId = -1;
	bool m_Connected = false;
	bool m_Ready = false;
	// True when the server drives this seat instead of a client. The seat keeps
	// m_ClientId == -1 so no code path can mistake it for a connected player.
	bool m_Bot = false;
	// True when this seat was handed to the server mid hand because its human
	// left. Only lives while that hand is running: EndHandToLobby and
	// ResetToLobby clear it together with the temporary bot flag so the seat can
	// be joined again in the next lobby.
	bool m_Handoff = false;
	bool m_IsLandlord = false;
	bool m_PassedThisRound = false;
	bool m_Doubled = false;
	bool m_Revealed = false;
	CCardList m_Hand;
	// Number of plays this seat has made in the current hand.
	int m_PlayCount = 0;
	// Total score accumulated over all hands of this table.
	int m_Score = 0;
	// Score change of the most recently settled hand.
	int m_LastDelta = 0;
};

// Result of one settled hand. Every multiplier is recorded separately so the
// presentation layer can show which factors actually applied.
struct CSettleResult
{
	bool m_Valid = false;
	bool m_LandlordWon = false;
	bool m_Spring = false;
	bool m_AntiSpring = false;
	int m_BidMultiplier = 1;
	int m_BombCount = 0;
	int m_RobCount = 0;
	int m_RevealMultiplier = 1;
	int m_SpringMultiplier = 1;
	// Combined multiplier applied to the base score of one farmer stake.
	int m_PotMultiplier = 1;
	int m_aFarmerDouble[MAX_SEATS] = {1, 1, 1, 1};
	int m_BaseScore = 1;
	int m_aDelta[MAX_SEATS] = {};
	int m_LandlordSeat = -1;
	int m_WinnerSeat = -1;
};

class CTableSession
{
public:
	CTableSession();
	~CTableSession();

	// Returns false and leaves the session uninitialized for unsupported
	// configurations, notably seat counts other than three.
	bool Init(const CConfig &Config);
	// Deterministic variant used by tests. The seed array is copied.
	bool Init(const CConfig &Config, const uint64_t aSeed[2]);

	bool IsInitialized() const { return m_Initialized; }
	const CConfig &Config() const { return m_Config; }
	ESessionState State() const { return m_State; }
	int SeatCount() const { return m_Config.m_SeatCount; }
	int HandIndex() const { return m_HandIndex; }
	int TickCount() const { return m_Tick; }
	// Session tick the current phase started at, and the number of ticks it lasts.
	// Both are zero in a phase without a deadline, which is the lobby.
	int StateStartTick() const { return m_StateStartTick; }
	int StateDurationTicks() const { return m_StateDuration; }

	// Seat management. Returns -1 when no seat holds the client.
	int SeatOfClient(int ClientId) const;
	bool SetSeatClient(int Seat, int ClientId);
	void ClearSeat(int Seat);
	void SetConnected(int Seat, bool Connected);
	int ClientInSeat(int Seat) const;

	// Server driven seat management. A bot seat is occupied and connected from
	// the session's point of view, but has no client id, so it is never mistaken
	// for a real player. An ordinary bot seat can always be taken over by a
	// client in the lobby; a handed off seat is reserved for the running hand
	// until the hand returns to LOBBY.
	bool IsBot(int Seat) const;
	void SetBot(int Seat, bool Bot);
	bool IsHandoff(int Seat) const;
	// Hands a seat over to the server for the remainder of the running hand.
	// Returns false in LOBBY, where leaving releases the seat instead.
	bool HandOffSeat(int Seat);
	// Picks the first seat a joining human may take in LOBBY: an empty seat
	// first, otherwise a non-handoff bot seat. Returns -1 when no seat is
	// joinable or a hand is already running.
	int PickJoinableSeat() const;
	bool HasHumanSeat() const;

	const CSeatState &Seat(int Seat) const;
	// True when the seat is waiting for a decision right now.
	bool IsActingSeat(int Seat) const;
	int ActingSeat() const;
	// Remaining ticks of the current deadline, or -1 when the state has none.
	int DeadlineTicks() const;
	// Multiplier currently at stake, for display.
	int CurrentMultiplier() const;
	// Landlord of the current or last hand, or -1.
	int LandlordSeat() const { return m_LandlordSeat; }
	// Session tick at which the landlord was determined and the bottom cards
	// became public, or -1 before that moment. The presentation layer shows the
	// three bottom cards face up from this tick on; the cardboard values are
	// never public before it.
	int LandlordAssignedTick() const { return m_LandlordAssignedTick; }
	// True once the three bottom cards have entered the landlord's hand. While
	// false and the landlord is known, the session is in BOTTOM_REVEAL and shows
	// them face up on the table before delivering them.
	bool BottomCardsDelivered() const { return m_BottomCardsDelivered; }
	// Session tick at which the bottom cards entered the landlord's hand, or -1
	// before delivery. The presentation layer animates their flight into the
	// landlord's hand from this tick on.
	int BottomDeliveredTick() const { return m_BottomDeliveredTick; }

	const CPlay &LastPlay() const { return m_LastPlay; }
	int LastPlaySeat() const { return m_LastPlaySeat; }
	// Session tick the current play was made at, or -1 when there is none. The
	// presentation layer animates a card from this tick onwards.
	int LastPlayTick() const { return m_LastPlayTick; }
	const CCardList &BottomCards() const { return m_BottomCards; }
	// Highest bid accepted so far in the bidding round, 0 when nobody bid yet.
	int HighestBid() const { return m_BidHighest; }
	// True while the seat to act may play any combination, which holds at the
	// start of the hand and after two consecutive passes.
	bool IsRoundOpen() const { return m_RoundOpen; }
	// True when the seat may still double its own stake: a farmer that has not
	// doubled yet, before its first play of the hand.
	bool CanDouble(int Seat) const;
	// True when the landlord may still reveal, that is before the first play.
	bool CanLandlordReveal() const;
	// The bottom cards are only public once the landlord is determined.
	bool BottomCardsPublic() const { return m_LandlordSeat >= 0; }
	int BombCount() const { return m_BombCount; }

	const CSettleResult &SettleResult() const { return m_Settle; }

	// Public record of this hand, in the order the actions were applied. It is
	// cleared when a new hand is dealt, so a bot can never mix two hands.
	const std::vector<CActionRecord> &ActionHistory() const { return m_aHistory; }
	// Bidding facts, public by definition: everybody heard the bids.
	int LandlordCandidate() const { return m_LandlordCandidate; }
	int BidsTaken() const { return m_BidsTaken; }
	// True once the landlord revealed the hand; the reveal doubles the stake.
	bool Revealed() const { return m_Revealed; }

	// Advances timers and performs delegated actions on expiry. Never changes
	// rules state other than through the same validated paths used by DoAction.
	void Tick();

	// Applies one player action. On rejection the session state, hands, bottom
	// cards, acting seat and random state are left untouched and a reason is
	// written to pError. pError may be null.
	bool DoAction(const CAction &Action, char *pError = nullptr, int ErrorSize = 0);

	// Convenience wrappers used by the presentation layer and by tests.
	bool Ready(int Seat, char *pError = nullptr, int ErrorSize = 0);
	// Starts the hand when every seat is already occupied and ready, without a
	// further Ready press. Ready() runs this check only inside the call that sets
	// m_Ready, so a seat that becomes ready later through SetBot (the lobby AI
	// switch) would leave a complete table sitting in the lobby. Returns true only
	// when a hand was actually started; a table that is not complete yet reports
	// false with pError untouched, because that is the normal state and not an
	// error.
	bool TryStartFullTable(char *pError = nullptr, int ErrorSize = 0);
	bool Bid(int Seat, int Value, char *pError = nullptr, int ErrorSize = 0);
	bool Rob(int Seat, char *pError = nullptr, int ErrorSize = 0);
	// Explicitly declines to rob, ending this seat's single rob turn. A timeout
	// takes the same path, so both consume exactly one turn.
	bool DeclineRob(int Seat, char *pError = nullptr, int ErrorSize = 0);
	// Declines the optional reveal. Revealing doubles the stake, so it must never
	// be inferred from a timeout or from a generic confirm action.
	bool DeclineReveal(char *pError = nullptr, int ErrorSize = 0);
	bool Reveal(int Seat, char *pError = nullptr, int ErrorSize = 0);
	bool Double(int Seat, char *pError = nullptr, int ErrorSize = 0);
	bool Play(int Seat, const CCardList &Cards, char *pError = nullptr, int ErrorSize = 0);
	bool Pass(int Seat, char *pError = nullptr, int ErrorSize = 0);

	// Returns to the lobby, keeping accumulated scores.
	void ResetToLobby();

	// Applies the stake configuration of the deployment. Only a lobby may change
	// the stake: a running hand already promised its multipliers, so a change is
	// rejected there and applied by the next lobby instead. Returns true when a
	// value actually changed.
	bool SetStakeConfig(int BaseScore, int MaxMultiplier);

	// Pure scoring function, exposed so the exact formula is testable without
	// driving a full hand. All hands of one seat transfer to or from the
	// landlord, so the sum of the deltas is always zero.
	static CSettleResult ComputeSettle(const CConfig &Config, int BidMultiplier, int BombCount,
		int RobCount, bool Revealed, int LandlordSeat, int WinnerSeat,
		const int *pPlayCounts, const bool *pFarmerDoubled, int SeatCount);

private:
	CConfig m_Config;
	bool m_Initialized = false;
	ESessionState m_State = ESessionState::LOBBY;
	int m_Tick = 0;
	int m_Deadline = -1;
	int m_StateStartTick = 0;
	int m_StateDuration = 0;
	int m_HandIndex = 0;
	int m_RedealCount = 0;

	uint64_t m_aMasterSeed[2] = {0, 0};
	CCardList m_BottomCards;

	CSeatState m_aSeats[MAX_SEATS];

	int m_CurrentSeat = -1;
	int m_FirstBidSeat = -1;
	int m_BidHighest = 0;
	int m_BidSeat = -1;
	int m_BidsTaken = 0;
	int m_BidMultiplier = 1;
	int m_LandlordCandidate = -1;

	int m_RobCount = 0;
	int m_RobTurns = 0;

	int m_LandlordSeat = -1;
	int m_LandlordAssignedTick = -1;
	bool m_BottomCardsDelivered = false;
	int m_BottomDeliveredTick = -1;
	bool m_Revealed = false;

	CPlay m_LastPlay;
	int m_LastPlaySeat = -1;
	int m_LastPlayTick = -1;
	// A round is open when the seat to act may play any legal combination,
	// which happens at the start of the hand and after two consecutive passes.
	bool m_RoundOpen = true;
	int m_ConsecutivePasses = 0;
	int m_BombCount = 0;
	int m_WinnerSeat = -1;

	CSettleResult m_Settle;
	bool m_HandSettled = false;
	std::vector<CActionRecord> m_aHistory;

	void ResetHandState();
	// True when the seat can be acted for: either a connected client holds it, or
	// the server drives it. Empty and disconnected human seats are not occupied.
	bool SeatOccupied(int Seat) const;
	bool StartHand(char *pError, int ErrorSize);
	void EnterState(ESessionState State, int Ticks);
	// Opens a new deadline window inside the current phase. Every place that
	// starts a new turn calls this instead of assigning the deadline, because the
	// presentation layer derives the countdown from the window.
	void RestartDeadline(int Ticks);
	void NextSeat();
	bool BeginBidding(char *pError, int ErrorSize);
	void AdvanceBidding();
	bool BeginRobbing(char *pError, int ErrorSize);
	void AdvanceRobbing();
	void BeginLandlordReveal();
	void DeliverBottomCards();
	void StartPlaying();
	bool Settle(char *pError, int ErrorSize);
	void EndHandToLobby();
	void PrepareSeatsForLobby();
	// Delegated action for a seat that timed out or is disconnected. Returns
	// false when no legal delegated action exists.
	bool Delegate(int Seat, char *pError, int ErrorSize);
	bool ValidateTurn(int Seat, char *pError, int ErrorSize) const;
	bool ApplyPlay(int Seat, const CCardList &Cards, char *pError, int ErrorSize);
	void ApplyPass(int Seat);
	// Appends one applied action to the public record.
	void RecordAction(int Seat, EActionType Type, int Value, const CCardList &Cards);
	void AddError(char *pError, int ErrorSize, const char *pMessage) const;
};

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_SESSION_H
