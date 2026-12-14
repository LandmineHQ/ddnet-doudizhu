#include "session.h"

#include <base/secure.h>
#include <base/str.h>

#include <game/prng.h>

#include <algorithm>
#include <cstring>

namespace doudizhu
{
namespace
{
constexpr int HAND_SIZE_THREE_SEATS = 17;
constexpr int BOTTOM_SIZE = 3;
constexpr int MAX_BID = 3;
// A hand where nobody bids is redealt. The cap stops a pathological loop if a
// future rule change makes every deal unbiddable.
constexpr int MAX_REDEALS = 16;
// Upper bound on a multiplier exponent, so a contrived sequence of bombs cannot
// overflow the int score.
constexpr int MAX_EXPONENT = 20;

void DeriveSeed(uint64_t aOut[2], const uint64_t aMaster[2], uint64_t HandIndex)
{
	// SplitMix64 mixing keeps consecutive hand indices far apart and avoids
	// reusing a stream between hands.
	uint64_t State = aMaster[0] ^ (HandIndex * 0x9E3779B97F4A7C15ULL);
	State ^= aMaster[1] + 0xBF58476D1CE4E5B9ULL;
	State += 0x94D049BB133111EBULL;
	State ^= State >> 30;
	State *= 0xBF58476D1CE4E5B9ULL;
	State ^= State >> 27;
	State *= 0x94D049BB133111EBULL;
	State ^= State >> 31;
	aOut[0] = State;

	uint64_t Second = aMaster[1] ^ ((HandIndex + 1) * 0xD6E8FEB86659FD93ULL);
	Second ^= aMaster[0] + 0xA24BAED4963EE407ULL;
	Second += 0x9FB21C651E98DF25ULL;
	Second ^= Second >> 29;
	Second *= 0xBF58476D1CE4E5B9ULL;
	Second ^= Second >> 32;
	aOut[1] = Second;
}

bool IsCardInHand(const CCardList &Hand, const CCard &Card, bool *pUsed)
{
	for(size_t Index = 0; Index < Hand.size(); Index++)
	{
		if(pUsed[Index])
			continue;
		if(Hand[Index] == Card)
		{
			pUsed[Index] = true;
			return true;
		}
	}
	return false;
}

int Pow2Capped(int Exponent, int Cap)
{
	if(Exponent <= 0)
		return 1;
	return std::min(1 << std::min(Exponent, MAX_EXPONENT), Cap);
}

// One multiplication of the stake chain, clamped right after the product. The
// factors are read as at least 1 so a misconfigured multiplier cannot invert the
// sign of the stake, and the product is formed in 64 bit so no intermediate can
// overflow before the cap is applied.
int MulCapped(int64_t A, int64_t B, int64_t Cap)
{
	return static_cast<int>(std::min<int64_t>(std::max<int64_t>(A, 1) * std::max<int64_t>(B, 1), Cap));
}
} // namespace

const char *SessionStateName(ESessionState State)
{
	switch(State)
	{
	case ESessionState::LOBBY: return "lobby";
	case ESessionState::DEALING: return "dealing";
	case ESessionState::BIDDING: return "bidding";
	case ESessionState::ROBBING: return "robbing";
	case ESessionState::BOTTOM_REVEAL: return "bottom-reveal";
	case ESessionState::REVEAL: return "reveal";
	case ESessionState::PLAYING: return "playing";
	case ESessionState::SETTLING: return "settling";
	default: return "unknown";
	}
}

const char *ActionTypeName(EActionType Type)
{
	switch(Type)
	{
	case EActionType::READY: return "ready";
	case EActionType::BID: return "bid";
	case EActionType::ROB: return "rob";
	case EActionType::DECLINE_ROB: return "decline-rob";
	case EActionType::REVEAL: return "reveal";
	case EActionType::DOUBLE: return "double";
	case EActionType::PLAY: return "play";
	case EActionType::PASS: return "pass";
	default: return "unknown";
	}
}

CTableSession::CTableSession() = default;
CTableSession::~CTableSession() = default;

bool CTableSession::Init(const CConfig &Config)
{
	uint64_t aSeed[2];
	secure_random_fill(aSeed, sizeof(aSeed));
	return Init(Config, aSeed);
}

bool CTableSession::Init(const CConfig &Config, const uint64_t aSeed[2])
{
	m_Config = Config;
	m_Initialized = false;
	m_State = ESessionState::LOBBY;
	m_Tick = 0;
	m_Deadline = -1;
	m_HandIndex = 0;
	m_RedealCount = 0;
	m_aMasterSeed[0] = aSeed[0];
	m_aMasterSeed[1] = aSeed[1];
	m_Settle = CSettleResult();

	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		const int ClientId = m_aSeats[Seat].m_ClientId;
		const int Score = m_aSeats[Seat].m_Score;
		m_aSeats[Seat] = CSeatState();
		m_aSeats[Seat].m_ClientId = ClientId;
		m_aSeats[Seat].m_Connected = ClientId >= 0;
		m_aSeats[Seat].m_Score = Score;
	}

	// Only the three seat table has a defined deal and scoring rule set in this
	// version. Other seat counts must not silently use three seat numbers.
	if(Config.m_SeatCount != 3 || Config.m_BaseScore <= 0)
		return false;
	if(Config.m_BidTicks <= 0 || Config.m_PlayTicks <= 0 || Config.m_RobTicks <= 0 ||
		Config.m_RevealTicks <= 0 || Config.m_SettleTicks <= 0 || Config.m_DealTicks <= 0)
		return false;
	if(Config.m_RobMax < 0 || Config.m_RobMax > MAX_SEATS)
		return false;
	if(Config.m_BottomRevealTicks < 0)
		return false;
	if(Config.m_RevealMultiplier < 1 || Config.m_MaxMultiplier < 1)
		return false;

	m_Initialized = true;
	ResetHandState();
	return true;
}

int CTableSession::SeatOfClient(int ClientId) const
{
	if(ClientId < 0)
		return -1;
	for(int Seat = 0; Seat < m_Config.m_SeatCount; Seat++)
	{
		if(m_aSeats[Seat].m_ClientId == ClientId)
			return Seat;
	}
	return -1;
}

bool CTableSession::SetSeatClient(int Seat, int ClientId)
{
	if(Seat < 0 || Seat >= MAX_SEATS || ClientId < 0)
		return false;
	for(int Other = 0; Other < m_Config.m_SeatCount; Other++)
	{
		if(Other != Seat && m_aSeats[Other].m_ClientId == ClientId)
			return false;
	}
	m_aSeats[Seat].m_ClientId = ClientId;
	m_aSeats[Seat].m_Connected = true;
	m_aSeats[Seat].m_Ready = false;
	m_aSeats[Seat].m_Handoff = false;
	return true;
}

void CTableSession::ClearSeat(int Seat)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	const int ClientId = m_aSeats[Seat].m_ClientId;
	m_aSeats[Seat].m_ClientId = -1;
	m_aSeats[Seat].m_Connected = false;
	m_aSeats[Seat].m_Ready = false;
	m_aSeats[Seat].m_Handoff = false;
	// A released seat must not keep the cards of a hand nobody is playing any
	// more: the next owner would otherwise receive a stale hand. Scores and the
	// last delta stay, because the table keeps showing the running result.
	m_aSeats[Seat].m_Hand.clear();
	m_aSeats[Seat].m_PlayCount = 0;
	m_aSeats[Seat].m_IsLandlord = false;
	m_aSeats[Seat].m_PassedThisRound = false;
	m_aSeats[Seat].m_Doubled = false;
	m_aSeats[Seat].m_Revealed = false;
}

void CTableSession::SetConnected(int Seat, bool Connected)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	// A bot seat has no client id but is always reachable for the session, so the
	// client id requirement does not apply to it.
	if(m_aSeats[Seat].m_Bot)
	{
		m_aSeats[Seat].m_Connected = Connected;
		return;
	}
	m_aSeats[Seat].m_Connected = Connected && m_aSeats[Seat].m_ClientId >= 0;
}

bool CTableSession::IsBot(int Seat) const
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return false;
	return m_aSeats[Seat].m_Bot;
}

void CTableSession::SetBot(int Seat, bool Bot)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	m_aSeats[Seat].m_Bot = Bot;
	if(Bot)
	{
		// A bot is never backed by a client, so drop any client id to keep seat
		// ownership unambiguous, and mark it present and ready so the lobby can
		// start without waiting for a Ready press nobody would send.
		m_aSeats[Seat].m_ClientId = -1;
		m_aSeats[Seat].m_Connected = true;
		m_aSeats[Seat].m_Ready = true;
	}
	else
	{
		m_aSeats[Seat].m_Handoff = false;
		if(m_aSeats[Seat].m_ClientId < 0)
		{
			m_aSeats[Seat].m_Connected = false;
			m_aSeats[Seat].m_Ready = false;
		}
	}
}

bool CTableSession::IsHandoff(int Seat) const
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return false;
	return m_aSeats[Seat].m_Handoff;
}

bool CTableSession::HandOffSeat(int Seat)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return false;
	if(m_State == ESessionState::LOBBY)
		return false;
	SetBot(Seat, true);
	m_aSeats[Seat].m_Handoff = true;
	return true;
}

int CTableSession::PickJoinableSeat() const
{
	if(m_State != ESessionState::LOBBY)
		return -1;
	for(int Seat = 0; Seat < m_Config.m_SeatCount; Seat++)
	{
		if(m_aSeats[Seat].m_ClientId < 0 && !m_aSeats[Seat].m_Bot)
			return Seat;
	}
	for(int Seat = 0; Seat < m_Config.m_SeatCount; Seat++)
	{
		if(m_aSeats[Seat].m_ClientId >= 0)
			continue;
		if(!m_aSeats[Seat].m_Bot || m_aSeats[Seat].m_Handoff)
			continue;
		return Seat;
	}
	return -1;
}

bool CTableSession::HasHumanSeat() const
{
	for(int Seat = 0; Seat < m_Config.m_SeatCount; Seat++)
	{
		if(!m_aSeats[Seat].m_Bot && m_aSeats[Seat].m_ClientId >= 0)
			return true;
	}
	return false;
}

bool CTableSession::SeatOccupied(int Seat) const
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return false;
	const CSeatState &State = m_aSeats[Seat];
	if(State.m_Bot)
		return State.m_Connected;
	return State.m_ClientId >= 0 && State.m_Connected;
}

int CTableSession::ClientInSeat(int Seat) const
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return -1;
	return m_aSeats[Seat].m_ClientId;
}

const CSeatState &CTableSession::Seat(int Seat) const
{
	static const CSeatState s_Empty;
	if(Seat < 0 || Seat >= MAX_SEATS)
		return s_Empty;
	return m_aSeats[Seat];
}

bool CTableSession::IsActingSeat(int Seat) const
{
	if(!m_Initialized || Seat < 0 || Seat >= m_Config.m_SeatCount)
		return false;
	switch(m_State)
	{
	case ESessionState::BIDDING:
	case ESessionState::ROBBING:
	case ESessionState::REVEAL:
	case ESessionState::PLAYING:
		return m_CurrentSeat == Seat;
	default:
		return false;
	}
}

int CTableSession::ActingSeat() const
{
	return IsActingSeat(m_CurrentSeat) ? m_CurrentSeat : -1;
}

int CTableSession::DeadlineTicks() const
{
	if(m_Deadline < 0)
		return -1;
	return std::max(0, m_Deadline - m_Tick);
}

int CTableSession::CurrentMultiplier() const
{
	// The multiplier at stake for one farmer stake, before the farmer's own
	// doubling. Presentation combines it with the settle factors. Every product is
	// formed in 64 bit and clamped right after, so the cap alone decides the bound.
	int64_t Multiplier = std::max(1, m_BidMultiplier);
	if(m_Config.m_RobEnabled)
		Multiplier = MulCapped(Multiplier, Pow2Capped(m_RobCount, m_Config.m_MaxMultiplier), m_Config.m_MaxMultiplier);
	if(m_Revealed && m_Config.m_RevealEnabled)
		Multiplier = MulCapped(Multiplier, m_Config.m_RevealMultiplier, m_Config.m_MaxMultiplier);
	Multiplier = MulCapped(Multiplier, Pow2Capped(m_BombCount, m_Config.m_MaxMultiplier), m_Config.m_MaxMultiplier);
	return static_cast<int>(Multiplier);
}

void CTableSession::ResetHandState()
{
	m_BottomCards.clear();
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_aSeats[Seat].m_Hand.clear();
		m_aSeats[Seat].m_IsLandlord = false;
		m_aSeats[Seat].m_PassedThisRound = false;
		m_aSeats[Seat].m_Doubled = false;
		m_aSeats[Seat].m_Revealed = false;
		m_aSeats[Seat].m_PlayCount = 0;
	}

	m_CurrentSeat = -1;
	m_FirstBidSeat = -1;
	m_BidHighest = 0;
	m_BidSeat = -1;
	m_BidsTaken = 0;
	m_BidMultiplier = 1;
	m_LandlordCandidate = -1;
	m_RobCount = 0;
	m_RobTurns = 0;
	m_LandlordSeat = -1;
	m_LandlordAssignedTick = -1;
	m_BottomCardsDelivered = false;
	m_BottomDeliveredTick = -1;
	m_Revealed = false;
	m_LastPlay = CPlay();
	m_LastPlaySeat = -1;
	m_LastPlayTick = -1;
	m_RoundOpen = true;
	m_ConsecutivePasses = 0;
	m_BombCount = 0;
	m_WinnerSeat = -1;
	m_HandSettled = false;
	// The public record belongs to one hand only. A bot that reasons from it must
	// never see an action of the previous hand mixed into the current one.
	m_aHistory.clear();
}

// Appends one applied action to the public record. Only called from the
// validated paths that actually changed the session state, so the record is a
// fact every seat could observe rather than an intention.
void CTableSession::RecordAction(int Seat, EActionType Type, int Value, const CCardList &Cards)
{
	CActionRecord Record;
	Record.m_Seat = Seat;
	Record.m_Type = Type;
	Record.m_Value = Value;
	Record.m_Cards = Cards;
	m_aHistory.push_back(Record);
}

void CTableSession::EnterState(ESessionState State, int Ticks)
{
	m_State = State;
	RestartDeadline(Ticks);
}

// Starts a new deadline window inside the current phase. The presentation layer
// draws the countdown from the window, so every place that opens a new turn has
// to go through here; assigning m_Deadline alone would leave the window at the
// start of the phase and the bar would stay empty after the first turn.
void CTableSession::RestartDeadline(int Ticks)
{
	m_Deadline = Ticks > 0 ? m_Tick + Ticks : -1;
	m_StateStartTick = Ticks > 0 ? m_Tick : 0;
	m_StateDuration = Ticks > 0 ? Ticks : 0;
}

bool CTableSession::StartHand(char *pError, int ErrorSize)
{
	if(!m_Initialized)
	{
		AddError(pError, ErrorSize, "session not initialized");
		return false;
	}
	// A hand needs every seat occupied, either by a connected client or by the
	// server. This is checked before any card is dealt, so a rejected start
	// leaves the session untouched.
	for(int Seat = 0; Seat < m_Config.m_SeatCount; Seat++)
	{
		if(SeatOccupied(Seat))
			continue;
		AddError(pError, ErrorSize, "all seats must be occupied and connected");
		return false;
	}

	uint64_t aSeed[2];
	DeriveSeed(aSeed, m_aMasterSeed,
		static_cast<uint64_t>(m_HandIndex) * static_cast<uint64_t>(MAX_SEATS) + static_cast<uint64_t>(m_RedealCount));
	CPrng Prng;
	Prng.Seed(aSeed);

	// The whole deck is shuffled and dealt into a local structure first, so a
	// failure cannot leave a half-dealt hand in the session.
	CCardList Deck = StandardDeck();
	if(!ShuffleDeck(Deck, [&Prng]() { return Prng.RandomBits(); }))
	{
		AddError(pError, ErrorSize, "shuffle failed");
		return false;
	}
	CCardList aHands[MAX_SEATS];
	CCardList Bottom;
	for(int Seat = 0; Seat < m_Config.m_SeatCount; Seat++)
	{
		aHands[Seat].assign(Deck.begin() + Seat * HAND_SIZE_THREE_SEATS,
			Deck.begin() + (Seat + 1) * HAND_SIZE_THREE_SEATS);
		SortCards(aHands[Seat]);
	}
	Bottom.assign(Deck.end() - BOTTOM_SIZE, Deck.end());
	SortCards(Bottom);

	ResetHandState();
	// The settlement of the previous hand is cleared only when the next hand is
	// actually dealt, so the lobby can keep showing the last result.
	m_Settle = CSettleResult();
	for(int Seat = 0; Seat < m_Config.m_SeatCount; Seat++)
		m_aSeats[Seat].m_Hand = aHands[Seat];
	m_BottomCards = Bottom;

	// The first bidder rotates with the hand index so the same seat is not
	// always first. Dealing is a short explicit phase, not an instant jump, so
	// the presentation layer can animate it.
	m_FirstBidSeat = m_HandIndex % m_Config.m_SeatCount;
	m_CurrentSeat = m_FirstBidSeat;
	EnterState(ESessionState::DEALING, m_Config.m_DealTicks);
	return true;
}

bool CTableSession::BeginBidding(char *pError, int ErrorSize)
{
	// Occupancy has to be judged the same way as in StartHand: a server driven
	// seat has no client id but is present, and refusing it here would undo the
	// single human table right after the deal.
	for(int Seat = 0; Seat < m_Config.m_SeatCount; Seat++)
	{
		if(!SeatOccupied(Seat))
		{
			AddError(pError, ErrorSize, "all seats must be occupied and connected");
			return false;
		}
	}

	m_CurrentSeat = m_FirstBidSeat;
	m_BidHighest = 0;
	m_BidSeat = -1;
	m_BidsTaken = 0;
	m_BidMultiplier = 1;
	EnterState(ESessionState::BIDDING, m_Config.m_BidTicks);
	return true;
}

void CTableSession::NextSeat()
{
	if(m_Config.m_SeatCount <= 0)
		return;
	m_CurrentSeat = (m_CurrentSeat + 1) % m_Config.m_SeatCount;
}

void CTableSession::AdvanceBidding()
{
	// A bid of 3 cannot be beaten, and every seat has had its single bid.
	if(m_BidsTaken >= m_Config.m_SeatCount || m_BidHighest >= MAX_BID)
	{
		if(m_BidSeat < 0)
		{
			// Nobody bid: redeal from an independent seed stream.
			m_RedealCount++;
			if(m_RedealCount > MAX_REDEALS || !StartHand(nullptr, 0))
				ResetToLobby();
			return;
		}
		BeginRobbing(nullptr, 0);
		return;
	}
	NextSeat();
	RestartDeadline(m_Config.m_BidTicks);
}

bool CTableSession::BeginRobbing(char *pError, int ErrorSize)
{
	(void)pError;
	(void)ErrorSize;
	m_LandlordCandidate = m_BidSeat;
	m_BidMultiplier = std::max(1, m_BidHighest);

	if(!m_Config.m_RobEnabled || m_Config.m_RobMax <= 0 || m_Config.m_SeatCount <= 1)
	{
		BeginLandlordReveal();
		return true;
	}

	m_RobCount = 0;
	m_RobTurns = 0;
	// Robbing starts with the seat after the highest bidder.
	m_CurrentSeat = (m_BidSeat + 1) % m_Config.m_SeatCount;
	if(m_CurrentSeat == m_BidSeat)
	{
		BeginLandlordReveal();
		return true;
	}
	EnterState(ESessionState::ROBBING, m_Config.m_RobTicks);
	return true;
}

void CTableSession::AdvanceRobbing()
{
	m_RobTurns++;
	// Every seat other than the current candidate gets exactly one chance.
	if(m_RobTurns >= m_Config.m_SeatCount - 1 || m_RobCount >= m_Config.m_RobMax)
	{
		BeginLandlordReveal();
		return;
	}
	NextSeat();
	if(m_CurrentSeat == m_LandlordCandidate)
		NextSeat();
	RestartDeadline(m_Config.m_RobTicks);
}

void CTableSession::BeginLandlordReveal()
{
	m_LandlordSeat = m_LandlordCandidate;
	if(m_LandlordSeat < 0)
		m_LandlordSeat = m_BidSeat;
	if(m_LandlordSeat < 0)
	{
		m_RedealCount++;
		StartHand(nullptr, 0);
		return;
	}

	for(int Seat = 0; Seat < m_Config.m_SeatCount; Seat++)
		m_aSeats[Seat].m_IsLandlord = Seat == m_LandlordSeat;

	// From here on the bottom cards are public: they belong to the landlord.
	// The tick is what the projection times its reveal animation against.
	m_LandlordAssignedTick = m_Tick;

	// Show the three bottom cards face up for a fixed hold before handing them
	// to the landlord. During the hold the landlord still has 17 cards and no
	// seat acts, so the viewer has the whole window to read them.
	if(m_Config.m_BottomRevealTicks > 0)
	{
		m_CurrentSeat = -1;
		EnterState(ESessionState::BOTTOM_REVEAL, m_Config.m_BottomRevealTicks);
		return;
	}

	DeliverBottomCards();
}

void CTableSession::DeliverBottomCards()
{
	if(m_LandlordSeat < 0 || m_LandlordSeat >= m_Config.m_SeatCount)
		return;

	CCardList &Hand = m_aSeats[m_LandlordSeat].m_Hand;
	Hand.insert(Hand.end(), m_BottomCards.begin(), m_BottomCards.end());
	SortCards(Hand);

	m_BottomCardsDelivered = true;
	m_BottomDeliveredTick = m_Tick;
	m_CurrentSeat = m_LandlordSeat;
	if(m_Config.m_RevealEnabled)
		EnterState(ESessionState::REVEAL, m_Config.m_RevealTicks);
	else
		StartPlaying();
}

void CTableSession::StartPlaying()
{
	m_CurrentSeat = m_LandlordSeat;
	m_LastPlay = CPlay();
	m_LastPlaySeat = -1;
	m_LastPlayTick = -1;
	m_RoundOpen = true;
	m_ConsecutivePasses = 0;
	m_BombCount = 0;
	for(int Seat = 0; Seat < m_Config.m_SeatCount; Seat++)
		m_aSeats[Seat].m_PassedThisRound = false;
	EnterState(ESessionState::PLAYING, m_Config.m_PlayTicks);
}

bool CTableSession::ValidateTurn(int Seat, char *pError, int ErrorSize) const
{
	if(!m_Initialized)
	{
		AddError(pError, ErrorSize, "session not initialized");
		return false;
	}
	if(Seat < 0 || Seat >= m_Config.m_SeatCount)
	{
		AddError(pError, ErrorSize, "invalid seat");
		return false;
	}
	if(!IsActingSeat(Seat))
	{
		AddError(pError, ErrorSize, "not your turn");
		return false;
	}
	return true;
}

bool CTableSession::DoAction(const CAction &Action, char *pError, int ErrorSize)
{
	switch(Action.m_Type)
	{
	case EActionType::READY: return Ready(Action.m_Seat, pError, ErrorSize);
	case EActionType::BID: return Bid(Action.m_Seat, Action.m_Value, pError, ErrorSize);
	case EActionType::ROB: return Rob(Action.m_Seat, pError, ErrorSize);
	case EActionType::DECLINE_ROB: return DeclineRob(Action.m_Seat, pError, ErrorSize);
	case EActionType::REVEAL: return Reveal(Action.m_Seat, pError, ErrorSize);
	case EActionType::DOUBLE: return Double(Action.m_Seat, pError, ErrorSize);
	case EActionType::PLAY: return Play(Action.m_Seat, Action.m_Cards, pError, ErrorSize);
	case EActionType::PASS: return Pass(Action.m_Seat, pError, ErrorSize);
	default:
		AddError(pError, ErrorSize, "unknown action");
		return false;
	}
}

bool CTableSession::Ready(int Seat, char *pError, int ErrorSize)
{
	if(!m_Initialized || Seat < 0 || Seat >= m_Config.m_SeatCount)
	{
		AddError(pError, ErrorSize, "invalid seat");
		return false;
	}
	if(m_State != ESessionState::LOBBY)
	{
		AddError(pError, ErrorSize, "not in lobby");
		return false;
	}
	if(!SeatOccupied(Seat))
	{
		AddError(pError, ErrorSize, "seat is empty or disconnected");
		return false;
	}
	m_aSeats[Seat].m_Ready = true;

	for(int Other = 0; Other < m_Config.m_SeatCount; Other++)
	{
		if(!SeatOccupied(Other) || !m_aSeats[Other].m_Ready)
			return true;
	}
	return StartHand(pError, ErrorSize);
}

bool CTableSession::TryStartFullTable(char *pError, int ErrorSize)
{
	if(!m_Initialized || m_State != ESessionState::LOBBY)
		return false;
	for(int Seat = 0; Seat < m_Config.m_SeatCount; Seat++)
	{
		if(!SeatOccupied(Seat) || !m_aSeats[Seat].m_Ready)
			return false;
	}
	return StartHand(pError, ErrorSize);
}

bool CTableSession::Bid(int Seat, int Value, char *pError, int ErrorSize)
{
	if(!m_Initialized || Seat < 0 || Seat >= m_Config.m_SeatCount)
	{
		AddError(pError, ErrorSize, "invalid seat");
		return false;
	}
	if(m_State != ESessionState::BIDDING)
	{
		AddError(pError, ErrorSize, "not bidding");
		return false;
	}
	if(!ValidateTurn(Seat, pError, ErrorSize))
		return false;
	if(Value < 0 || Value > MAX_BID)
	{
		AddError(pError, ErrorSize, "bid out of range");
		return false;
	}
	if(Value != 0 && Value <= m_BidHighest)
	{
		AddError(pError, ErrorSize, "bid must exceed the current bid");
		return false;
	}

	m_BidsTaken++;
	if(Value > 0)
	{
		m_BidHighest = Value;
		m_BidSeat = Seat;
	}
	RecordAction(Seat, EActionType::BID, Value, CCardList());
	AdvanceBidding();
	return true;
}

bool CTableSession::Rob(int Seat, char *pError, int ErrorSize)
{
	if(!m_Initialized || Seat < 0 || Seat >= m_Config.m_SeatCount)
	{
		AddError(pError, ErrorSize, "invalid seat");
		return false;
	}
	if(m_State != ESessionState::ROBBING)
	{
		AddError(pError, ErrorSize, "not robbing");
		return false;
	}
	if(!ValidateTurn(Seat, pError, ErrorSize))
		return false;
	if(Seat == m_LandlordCandidate)
	{
		AddError(pError, ErrorSize, "the landlord candidate cannot rob");
		return false;
	}
	if(m_RobCount >= m_Config.m_RobMax)
	{
		AddError(pError, ErrorSize, "rob limit reached");
		return false;
	}

	m_LandlordCandidate = Seat;
	m_RobCount++;
	RecordAction(Seat, EActionType::ROB, 0, CCardList());
	AdvanceRobbing();
	return true;
}

bool CTableSession::DeclineRob(int Seat, char *pError, int ErrorSize)
{
	if(!m_Initialized || Seat < 0 || Seat >= m_Config.m_SeatCount)
	{
		AddError(pError, ErrorSize, "invalid seat");
		return false;
	}
	if(m_State != ESessionState::ROBBING)
	{
		AddError(pError, ErrorSize, "not robbing");
		return false;
	}
	if(!ValidateTurn(Seat, pError, ErrorSize))
		return false;
	RecordAction(Seat, EActionType::DECLINE_ROB, 0, CCardList());
	AdvanceRobbing();
	return true;
}

bool CTableSession::Reveal(int Seat, char *pError, int ErrorSize)
{
	if(!m_Initialized || Seat < 0 || Seat >= m_Config.m_SeatCount)
	{
		AddError(pError, ErrorSize, "invalid seat");
		return false;
	}
	if(m_State != ESessionState::REVEAL)
	{
		AddError(pError, ErrorSize, "not in the reveal phase");
		return false;
	}
	if(Seat != m_LandlordSeat)
	{
		AddError(pError, ErrorSize, "only the landlord can reveal");
		return false;
	}
	if(!ValidateTurn(Seat, pError, ErrorSize))
		return false;
	m_Revealed = true;
	m_aSeats[Seat].m_Revealed = true;
	RecordAction(Seat, EActionType::REVEAL, 0, CCardList());
	StartPlaying();
	return true;
}

bool CTableSession::DeclineReveal(char *pError, int ErrorSize)
{
	if(!m_Initialized)
	{
		AddError(pError, ErrorSize, "session not initialized");
		return false;
	}
	if(m_State != ESessionState::REVEAL)
	{
		AddError(pError, ErrorSize, "not in the reveal phase");
		return false;
	}
	// Declining is always allowed for the acting seat: the reveal is optional
	// and must never be forced by a mistaken confirm. The decline is not a
	// distinct recorded action: it reveals no card and changes no hand, so the
	// record stays focused on facts that constrain what the other seats hold.
	StartPlaying();
	return true;
}

bool CTableSession::CanDouble(int Seat) const
{
	if(!m_Initialized || m_State != ESessionState::PLAYING)
		return false;
	if(!m_Config.m_FarmerDoubleEnabled)
		return false;
	if(Seat < 0 || Seat >= m_Config.m_SeatCount)
		return false;
	if(Seat == m_LandlordSeat)
		return false;
	// A farmer may double only before its first play of the hand.
	return !m_aSeats[Seat].m_Doubled && m_aSeats[Seat].m_PlayCount == 0;
}

bool CTableSession::CanLandlordReveal() const
{
	if(!m_Initialized || m_State != ESessionState::REVEAL)
		return false;
	if(!m_Config.m_RevealEnabled)
		return false;
	if(m_LandlordSeat < 0 || m_Revealed)
		return false;
	return true;
}

bool CTableSession::Double(int Seat, char *pError, int ErrorSize)
{
	if(!m_Initialized || Seat < 0 || Seat >= m_Config.m_SeatCount)
	{
		AddError(pError, ErrorSize, "invalid seat");
		return false;
	}
	if(m_State != ESessionState::PLAYING)
	{
		AddError(pError, ErrorSize, "doubling is only allowed while playing");
		return false;
	}
	if(!m_Config.m_FarmerDoubleEnabled)
	{
		AddError(pError, ErrorSize, "doubling is disabled");
		return false;
	}
	if(Seat == m_LandlordSeat)
	{
		AddError(pError, ErrorSize, "the landlord cannot double");
		return false;
	}
	if(m_aSeats[Seat].m_Doubled)
	{
		AddError(pError, ErrorSize, "already doubled");
		return false;
	}
	m_aSeats[Seat].m_Doubled = true;
	RecordAction(Seat, EActionType::DOUBLE, 0, CCardList());
	return true;
}

bool CTableSession::ApplyPlay(int Seat, const CCardList &Cards, char *pError, int ErrorSize)
{
	if(Cards.empty())
	{
		AddError(pError, ErrorSize, "no cards");
		return false;
	}
	const CPlay Play = EvaluatePlay(Cards);
	if(!Play.IsValid())
	{
		AddError(pError, ErrorSize, "not a legal combination");
		return false;
	}
	if(!m_RoundOpen && !CanFollow(Play, m_LastPlay))
	{
		AddError(pError, ErrorSize, "does not beat the previous play");
		return false;
	}

	// Ownership is checked against a usage mask so duplicated entries cannot
	// pass by referencing the same physical card twice.
	const CCardList &Hand = m_aSeats[Seat].m_Hand;
	bool aUsed[MAX_HAND_CARDS] = {};
	if(Hand.size() > MAX_HAND_CARDS)
	{
		AddError(pError, ErrorSize, "hand overflow");
		return false;
	}
	for(const CCard &Card : Cards)
	{
		if(!IsCardInHand(Hand, Card, aUsed))
		{
			AddError(pError, ErrorSize, "card not in hand");
			return false;
		}
	}

	// Commit: remove the cards, update the round, then check for a win.
	// The play is recorded before the round state changes so the record holds
	// the cards exactly as they were placed on the table.
	RecordAction(Seat, EActionType::PLAY, 0, Cards);
	CCardList &MutableHand = m_aSeats[Seat].m_Hand;
	for(const CCard &Card : Cards)
	{
		auto It = std::find(MutableHand.begin(), MutableHand.end(), Card);
		if(It != MutableHand.end())
			MutableHand.erase(It);
	}

	m_LastPlay = Play;
	m_LastPlaySeat = Seat;
	m_LastPlayTick = m_Tick;
	m_RoundOpen = false;
	m_ConsecutivePasses = 0;
	m_aSeats[Seat].m_PlayCount++;
	for(int Other = 0; Other < m_Config.m_SeatCount; Other++)
		m_aSeats[Other].m_PassedThisRound = false;
	if(Play.m_Combination == COMBO_BOMB || Play.m_Combination == COMBO_ROCKET)
		m_BombCount++;

	if(MutableHand.empty())
	{
		m_WinnerSeat = Seat;
		if(!Settle(pError, ErrorSize))
		{
			// Settlement must not leave a half-finished hand: restoring the flag
			// keeps SETTLING reachable on a later retry instead of silently
			// continuing a hand whose winner has no cards.
			m_HandSettled = false;
			return false;
		}
		return true;
	}

	NextSeat();
	RestartDeadline(m_Config.m_PlayTicks);
	return true;
}

void CTableSession::ApplyPass(int Seat)
{
	RecordAction(Seat, EActionType::PASS, 0, CCardList());
	m_aSeats[Seat].m_PassedThisRound = true;
	m_ConsecutivePasses++;
	// When every other seat passes, the lead returns to the seat that made the
	// last play, and the round opens again so any combination may be led.
	if(m_ConsecutivePasses >= m_Config.m_SeatCount - 1)
	{
		const int Leader = m_LastPlaySeat >= 0 ? m_LastPlaySeat : Seat;
		m_RoundOpen = true;
		m_LastPlay = CPlay();
		m_LastPlaySeat = -1;
		m_LastPlayTick = -1;
		m_ConsecutivePasses = 0;
		for(int Other = 0; Other < m_Config.m_SeatCount; Other++)
			m_aSeats[Other].m_PassedThisRound = false;
		m_CurrentSeat = Leader;
	}
	else
	{
		NextSeat();
	}
	RestartDeadline(m_Config.m_PlayTicks);
}

bool CTableSession::Play(int Seat, const CCardList &Cards, char *pError, int ErrorSize)
{
	if(!ValidateTurn(Seat, pError, ErrorSize))
		return false;
	if(m_State != ESessionState::PLAYING)
	{
		AddError(pError, ErrorSize, "not playing");
		return false;
	}
	return ApplyPlay(Seat, Cards, pError, ErrorSize);
}

bool CTableSession::Pass(int Seat, char *pError, int ErrorSize)
{
	if(!ValidateTurn(Seat, pError, ErrorSize))
		return false;
	if(m_State != ESessionState::PLAYING)
	{
		AddError(pError, ErrorSize, "not playing");
		return false;
	}
	// The leading seat of a new round must play; passing there is not a legal
	// action because the round would never progress.
	if(m_RoundOpen)
	{
		AddError(pError, ErrorSize, "must play when leading");
		return false;
	}
	ApplyPass(Seat);
	return true;
}

bool CTableSession::Delegate(int Seat, char *pError, int ErrorSize)
{
	switch(m_State)
	{
	case ESessionState::BIDDING:
		return Bid(Seat, 0, pError, ErrorSize);
	case ESessionState::ROBBING:
		return DeclineRob(Seat, pError, ErrorSize);
	case ESessionState::REVEAL:
		// Timing out means "do not reveal". Revealing is optional and must never
		// be inferred, because it doubles the stake.
		StartPlaying();
		return true;
	case ESessionState::PLAYING:
	{
		if(m_RoundOpen)
		{
			// Lead with the lowest single so the hand keeps progressing without
			// claiming any strategic knowledge.
			const CSeatState &State = m_aSeats[Seat];
			if(State.m_Hand.empty())
			{
				AddError(pError, ErrorSize, "no cards to lead");
				return false;
			}
			CCardList Card{State.m_Hand.front()};
			return Play(Seat, Card, pError, ErrorSize);
		}
		return Pass(Seat, pError, ErrorSize);
	}
	default:
		AddError(pError, ErrorSize, "no delegated action in this state");
		return false;
	}
}

void CTableSession::Tick()
{
	if(!m_Initialized)
		return;
	m_Tick++;

	if(m_Deadline < 0 || m_Tick < m_Deadline)
		return;

	switch(m_State)
	{
	case ESessionState::DEALING:
		BeginBidding(nullptr, 0);
		break;
	case ESessionState::BOTTOM_REVEAL:
		DeliverBottomCards();
		break;
	case ESessionState::BIDDING:
	case ESessionState::ROBBING:
	case ESessionState::REVEAL:
	case ESessionState::PLAYING:
		if(m_CurrentSeat < 0 || !Delegate(m_CurrentSeat, nullptr, 0))
		{
			// Never spin on a failing delegate: push the deadline so the session
			// keeps ticking while a human decides.
			RestartDeadline(m_Config.m_PlayTicks);
		}
		break;
	case ESessionState::SETTLING:
		EndHandToLobby();
		break;
	default:
		m_Deadline = -1;
		break;
	}
}

bool CTableSession::Settle(char *pError, int ErrorSize)
{
	if(m_HandSettled)
	{
		AddError(pError, ErrorSize, "hand already settled");
		return false;
	}

	int aPlayCounts[MAX_SEATS] = {};
	bool aDoubled[MAX_SEATS] = {};
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		aPlayCounts[Seat] = m_aSeats[Seat].m_PlayCount;
		aDoubled[Seat] = m_aSeats[Seat].m_Doubled;
	}

	// Spring, anti-spring and every multiplier are derived inside the pure
	// function from the same play counts, so the announced factors and the
	// actual transfer can never disagree.
	const CSettleResult Result = ComputeSettle(m_Config, m_BidMultiplier, m_BombCount, m_RobCount, m_Revealed,
		m_LandlordSeat, m_WinnerSeat, aPlayCounts, aDoubled, m_Config.m_SeatCount);
	if(!Result.m_Valid)
	{
		AddError(pError, ErrorSize, "settle failed");
		return false;
	}

	m_Settle = Result;
	m_HandSettled = true;
	for(int Seat = 0; Seat < m_Config.m_SeatCount; Seat++)
	{
		// The seat total is a running number over an unbounded number of hands, so
		// it saturates instead of wrapping into the opposite sign.
		m_aSeats[Seat].m_Score = SaturatingAdd(m_aSeats[Seat].m_Score, m_Settle.m_aDelta[Seat]);
		m_aSeats[Seat].m_LastDelta = m_Settle.m_aDelta[Seat];
	}

	EnterState(ESessionState::SETTLING, m_Config.m_SettleTicks);
	m_HandIndex++;
	m_RedealCount = 0;
	return true;
}

void CTableSession::PrepareSeatsForLobby()
{
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		if(m_aSeats[Seat].m_Handoff)
		{
			// A handoff only exists so the server can finish the hand the client
			// left mid round. Once the hand ends (through settlement or the redeal
			// cap), drop both the handoff mark and the temporary bot seat so the
			// seat can be joined again in the next lobby instead of locking the
			// table out of JOIN.
			m_aSeats[Seat].m_Handoff = false;
			m_aSeats[Seat].m_Bot = false;
			m_aSeats[Seat].m_Connected = false;
			m_aSeats[Seat].m_Ready = false;
			continue;
		}
		// A bot seat stays ready. Clearing it here cannot be recovered: DriveBotSeat
		// has no lobby action and FillBots skips seats that are already bots, so a
		// cleared bot seat would hold a full table in the lobby until a human toggled
		// it to human and back. Only a human has to ready up again.
		m_aSeats[Seat].m_Ready = m_aSeats[Seat].m_Bot;
	}
}

void CTableSession::EndHandToLobby()
{
	PrepareSeatsForLobby();
	ResetHandState();
	EnterState(ESessionState::LOBBY, -1);
}

CSettleResult CTableSession::ComputeSettle(const CConfig &Config, int BidMultiplier, int BombCount,
	int RobCount, bool Revealed, int LandlordSeat, int WinnerSeat,
	const int *pPlayCounts, const bool *pFarmerDoubled, int SeatCount)
{
	CSettleResult Result;
	if(SeatCount != 3 || LandlordSeat < 0 || LandlordSeat >= SeatCount ||
		WinnerSeat < 0 || WinnerSeat >= SeatCount || pPlayCounts == nullptr || pFarmerDoubled == nullptr)
		return Result;
	if(BidMultiplier < 1)
		BidMultiplier = 1;

	Result.m_Valid = true;
	Result.m_LandlordSeat = LandlordSeat;
	Result.m_WinnerSeat = WinnerSeat;
	Result.m_LandlordWon = WinnerSeat == LandlordSeat;
	Result.m_BidMultiplier = BidMultiplier;
	Result.m_BombCount = BombCount;
	Result.m_RobCount = RobCount;
	Result.m_RevealMultiplier = Revealed ? std::max(1, Config.m_RevealMultiplier) : 1;
	Result.m_BaseScore = Config.m_BaseScore;

	if(Result.m_LandlordWon)
	{
		// Spring: the landlord won and neither farmer ever played.
		Result.m_Spring = true;
		for(int Seat = 0; Seat < SeatCount; Seat++)
		{
			if(Seat != LandlordSeat && pPlayCounts[Seat] > 0)
				Result.m_Spring = false;
		}
	}
	else
	{
		// Anti-spring: a farmer won and the landlord played at most once.
		Result.m_AntiSpring = pPlayCounts[LandlordSeat] <= 1;
	}
	Result.m_SpringMultiplier = (Result.m_Spring || Result.m_AntiSpring) ? 2 : 1;

	int64_t Multiplier = BidMultiplier;
	Multiplier = MulCapped(Multiplier, Pow2Capped(BombCount, Config.m_MaxMultiplier), Config.m_MaxMultiplier);
	Multiplier = MulCapped(Multiplier, Pow2Capped(RobCount, Config.m_MaxMultiplier), Config.m_MaxMultiplier);
	Multiplier = MulCapped(Multiplier, Result.m_RevealMultiplier, Config.m_MaxMultiplier);
	Multiplier = MulCapped(Multiplier, Result.m_SpringMultiplier, Config.m_MaxMultiplier);
	Result.m_PotMultiplier = static_cast<int>(Multiplier);

	// Each farmer independently stakes base * pot * own doubling factor, and the
	// landlord is the counterparty of both. Summing the two farmer stakes makes
	// the three deltas cancel exactly, for a landlord or a farmer win alike.
	// The products are formed in 64 bit so that the widest configured base and
	// cap cannot overflow before the result is written to the int deltas.
	int64_t FarmerTotal = 0;
	int64_t aStake[MAX_SEATS] = {};
	for(int Seat = 0; Seat < SeatCount; Seat++)
	{
		if(Seat == LandlordSeat)
			continue;
		Result.m_aFarmerDouble[Seat] = pFarmerDoubled[Seat] ? 2 : 1;
		aStake[Seat] = std::min<int64_t>(static_cast<int64_t>(Config.m_BaseScore) * Multiplier * Result.m_aFarmerDouble[Seat], INT_MAX);
		FarmerTotal += aStake[Seat];
	}

	// A farmer delta is its own stake and the landlord delta is the sum of both.
	// The clamp to int is only reachable with base and cap at their maximum; on
	// the reachable range the three deltas still cancel exactly.
	const int64_t LandlordDelta = Result.m_LandlordWon ? FarmerTotal : -FarmerTotal;
	Result.m_aDelta[LandlordSeat] = static_cast<int>(std::clamp<int64_t>(LandlordDelta, INT_MIN, INT_MAX));
	for(int Seat = 0; Seat < SeatCount; Seat++)
	{
		if(Seat == LandlordSeat)
			continue;
		const int64_t Stake = Result.m_LandlordWon ? -aStake[Seat] : aStake[Seat];
		Result.m_aDelta[Seat] = static_cast<int>(std::clamp<int64_t>(Stake, INT_MIN, INT_MAX));
	}
	return Result;
}

void CTableSession::ResetToLobby()
{
	PrepareSeatsForLobby();
	ResetHandState();
	EnterState(ESessionState::LOBBY, -1);
}

bool CTableSession::SetStakeConfig(int BaseScore, int MaxMultiplier)
{
	// A running hand already announced its bid and its multipliers, so the stake
	// may only change between hands. Rejecting the change instead of applying it
	// keeps the settlement of the running hand honest, and the next lobby picks
	// the new value up.
	if(m_State != ESessionState::LOBBY)
		return false;
	if(BaseScore < 1 || MaxMultiplier < 1)
		return false;
	const bool Changed = m_Config.m_BaseScore != BaseScore || m_Config.m_MaxMultiplier != MaxMultiplier;
	m_Config.m_BaseScore = BaseScore;
	m_Config.m_MaxMultiplier = MaxMultiplier;
	return Changed;
}

void CTableSession::AddError(char *pError, int ErrorSize, const char *pMessage) const
{
	if(pError == nullptr || ErrorSize <= 0)
		return;
	str_copy(pError, pMessage, ErrorSize);
}

} // namespace doudizhu
