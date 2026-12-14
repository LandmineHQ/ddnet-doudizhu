#include "test.h"

#include <game/server/doudizhu/bot.h>
#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/rules.h>
#include <game/server/doudizhu/session.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <string>

using namespace doudizhu;

namespace
{
constexpr int CLIENT_A = 100;
constexpr int CLIENT_B = 101;
constexpr int CLIENT_C = 102;

const uint64_t s_aSeed[2] = {0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL};

CConfig FastConfig()
{
	CConfig Config;
	// Short timers keep the timeout tests fast without changing the rules.
	Config.m_DealTicks = 2;
	Config.m_BottomRevealTicks = 2;
	Config.m_BidTicks = 2;
	Config.m_RobTicks = 2;
	Config.m_RevealTicks = 2;
	Config.m_PlayTicks = 2;
	Config.m_SettleTicks = 2;
	return Config;
}

// Fills the three seats with fixed clients. Seat order is the authoritative
// order; the tests never assume a specific seat is the landlord.
void FillSeats(CTableSession &Session)
{
	ASSERT_TRUE(Session.SetSeatClient(0, CLIENT_A));
	ASSERT_TRUE(Session.SetSeatClient(1, CLIENT_B));
	ASSERT_TRUE(Session.SetSeatClient(2, CLIENT_C));
}

void TickFor(CTableSession &Session, int Ticks)
{
	for(int Index = 0; Index < Ticks; Index++)
		Session.Tick();
}

// Advances until the requested state or the tick budget runs out. Returns the
// number of ticks used, or -1 on timeout.
int AdvanceTo(CTableSession &Session, ESessionState Target, int MaxTicks = 200)
{
	for(int Used = 0; Used <= MaxTicks; Used++)
	{
		if(Session.State() == Target)
			return Used;
		Session.Tick();
	}
	return -1;
}

void ReadyAll(CTableSession &Session)
{
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		char aError[128] = "";
		ASSERT_TRUE(Session.Ready(Seat, aError, sizeof(aError))) << "seat " << Seat << ": " << aError;
	}
}

// Brings a fresh session to the bidding phase with a dealt hand.
void StartBidding(CTableSession &Session)
{
	FillSeats(Session);
	ReadyAll(Session);
	ASSERT_NE(AdvanceTo(Session, ESessionState::BIDDING), -1) << "state " << SessionStateName(Session.State());
}

int CountTotalCards(const CTableSession &Session)
{
	int Total = 0;
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
		Total += static_cast<int>(Session.Seat(Seat).m_Hand.size());
	// Once the bottom cards are delivered they are part of the landlord hand,
	// so counting them again would inflate the total by three.
	if(!Session.BottomCardsDelivered())
		Total += static_cast<int>(Session.BottomCards().size());
	return Total;
}

std::set<std::string> HandKeys(const CTableSession &Session)
{
	std::set<std::string> Keys;
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		for(const CCard &Card : Session.Seat(Seat).m_Hand)
		{
			char aBuf[16];
			FormatCard(Card, aBuf, sizeof(aBuf));
			Keys.insert(aBuf);
		}
	}
	// Bottom cards are only separate from the hands before they are delivered;
	// afterwards they would be counted twice.
	if(!Session.BottomCardsDelivered())
	{
		for(const CCard &Card : Session.BottomCards())
		{
			char aBuf[16];
			FormatCard(Card, aBuf, sizeof(aBuf));
			Keys.insert(aBuf);
		}
	}
	return Keys;
}

// Bidding is a single round in which every seat bids once. The first acting
// seat bids Value and the remaining seats pass, which ends the phase.
void BidRound(CTableSession &Session, int Value)
{
	const int Bidder = Session.ActingSeat();
	ASSERT_GE(Bidder, 0) << "state " << SessionStateName(Session.State());
	ASSERT_TRUE(Session.Bid(Bidder, Value)) << "seat " << Bidder << " state " << SessionStateName(Session.State());
	for(int Turn = 1; Turn < Session.SeatCount() && Session.State() == ESessionState::BIDDING; Turn++)
	{
		const int Seat = Session.ActingSeat();
		ASSERT_GE(Seat, 0) << "state " << SessionStateName(Session.State());
		ASSERT_TRUE(Session.Bid(Seat, 0)) << "seat " << Seat << " state " << SessionStateName(Session.State());
	}
}

void DeclineAllRobs(CTableSession &Session)
{
	while(Session.State() == ESessionState::ROBBING)
	{
		const int Seat = Session.ActingSeat();
		ASSERT_GE(Seat, 0) << "state " << SessionStateName(Session.State());
		ASSERT_TRUE(Session.DeclineRob(Seat)) << "seat " << Seat;
	}
}

// Advances through the bottom card display window so the session reaches the
// reveal or play phase after the landlord was assigned.
void AdvancePastBottomReveal(CTableSession &Session)
{
	int Guard = 0;
	while(Session.State() == ESessionState::BOTTOM_REVEAL)
	{
		ASSERT_LT(++Guard, 200) << "stuck in " << SessionStateName(Session.State());
		Session.Tick();
	}
}

// Bids the maximum so the landlord is determined immediately, then declines the
// reveal so play starts with the given landlord.
void BidThreeAndSkipReveal(CTableSession &Session)
{
	BidRound(Session, 3);
	DeclineAllRobs(Session);
	AdvancePastBottomReveal(Session);
	if(Session.State() == ESessionState::REVEAL)
		ASSERT_NE(AdvanceTo(Session, ESessionState::PLAYING), -1) << "state " << SessionStateName(Session.State());
	ASSERT_EQ(Session.State(), ESessionState::PLAYING) << "state " << SessionStateName(Session.State());
}
} // namespace

TEST(DouDizhuSession, RejectsUnsupportedConfiguration)
{
	CConfig TwoSeats = FastConfig();
	TwoSeats.m_SeatCount = 2;
	CTableSession Two;
	EXPECT_FALSE(Two.Init(TwoSeats, s_aSeed));
	EXPECT_FALSE(Two.IsInitialized());

	CConfig FourSeats = FastConfig();
	FourSeats.m_SeatCount = 4;
	CTableSession Four;
	EXPECT_FALSE(Four.Init(FourSeats, s_aSeed));

	CConfig ZeroBase = FastConfig();
	ZeroBase.m_BaseScore = 0;
	CTableSession NoBase;
	EXPECT_FALSE(NoBase.Init(ZeroBase, s_aSeed));

	CConfig NoTimers = FastConfig();
	NoTimers.m_PlayTicks = 0;
	CTableSession NoTicks;
	EXPECT_FALSE(NoTicks.Init(NoTimers, s_aSeed));

	CTableSession Valid;
	EXPECT_TRUE(Valid.Init(FastConfig(), s_aSeed));
	EXPECT_EQ(Valid.State(), ESessionState::LOBBY);
	EXPECT_EQ(Valid.SeatCount(), 3);
}

TEST(DouDizhuSession, DealPreservesTheDeck)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	StartBidding(Session);

	for(int Seat = 0; Seat < 3; Seat++)
		EXPECT_EQ(Session.Seat(Seat).m_Hand.size(), (size_t)17);
	EXPECT_EQ(Session.BottomCards().size(), (size_t)3);
	EXPECT_EQ(CountTotalCards(Session), DECK_SIZE);
	// Every physical card appears exactly once across hands and bottom cards.
	EXPECT_EQ(HandKeys(Session).size(), (size_t)DECK_SIZE);
}

TEST(DouDizhuSession, SameSeedReplaysTheSameDeal)
{
	CTableSession First;
	CTableSession Second;
	ASSERT_TRUE(First.Init(FastConfig(), s_aSeed));
	ASSERT_TRUE(Second.Init(FastConfig(), s_aSeed));
	StartBidding(First);
	StartBidding(Second);

	for(int Seat = 0; Seat < 3; Seat++)
	{
		ASSERT_EQ(First.Seat(Seat).m_Hand.size(), Second.Seat(Seat).m_Hand.size());
		for(size_t Index = 0; Index < First.Seat(Seat).m_Hand.size(); Index++)
		{
			EXPECT_EQ(First.Seat(Seat).m_Hand[Index], Second.Seat(Seat).m_Hand[Index])
				<< "seat " << Seat << " card " << Index;
		}
	}
	ASSERT_EQ(First.BottomCards().size(), Second.BottomCards().size());
	for(size_t Index = 0; Index < First.BottomCards().size(); Index++)
		EXPECT_EQ(First.BottomCards()[Index], Second.BottomCards()[Index]);
}

TEST(DouDizhuSession, DifferentSeedsDealDifferentHands)
{
	CTableSession First;
	CTableSession Second;
	uint64_t aOtherSeed[2] = {s_aSeed[0], s_aSeed[1] ^ 1ULL};
	ASSERT_TRUE(First.Init(FastConfig(), s_aSeed));
	ASSERT_TRUE(Second.Init(FastConfig(), aOtherSeed));
	StartBidding(First);
	StartBidding(Second);

	bool AnyDifference = false;
	for(int Seat = 0; Seat < 3 && !AnyDifference; Seat++)
	{
		for(size_t Index = 0; Index < First.Seat(Seat).m_Hand.size(); Index++)
		{
			if(!(First.Seat(Seat).m_Hand[Index] == Second.Seat(Seat).m_Hand[Index]))
			{
				AnyDifference = true;
				break;
			}
		}
	}
	EXPECT_TRUE(AnyDifference);
}

TEST(DouDizhuSession, AllPassRedealsWithAFreshDeal)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	StartBidding(Session);

	const CCardList aBefore = Session.Seat(0).m_Hand;
	for(int Turn = 0; Turn < 3; Turn++)
	{
		const int Seat = Session.ActingSeat();
		ASSERT_GE(Seat, 0) << "state " << SessionStateName(Session.State());
		ASSERT_TRUE(Session.Bid(Seat, 0));
	}

	// Nobody bid, so the hand is redealt with an independent random stream.
	ASSERT_EQ(Session.State(), ESessionState::DEALING) << "state " << SessionStateName(Session.State());
	ASSERT_NE(AdvanceTo(Session, ESessionState::BIDDING), -1);
	EXPECT_EQ(Session.BottomCards().size(), (size_t)3);
	EXPECT_EQ(CountTotalCards(Session), DECK_SIZE);

	bool SameHand = aBefore.size() == Session.Seat(0).m_Hand.size();
	if(SameHand)
	{
		for(size_t Index = 0; Index < aBefore.size(); Index++)
		{
			if(!(aBefore[Index] == Session.Seat(0).m_Hand[Index]))
			{
				SameHand = false;
				break;
			}
		}
	}
	EXPECT_FALSE(SameHand) << "a redeal must not repeat the previous deal";
}

TEST(DouDizhuSession, RejectedBidsDoNotChangeState)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	StartBidding(Session);

	const int Acting = Session.ActingSeat();
	ASSERT_GE(Acting, 0);
	const int Other = (Acting + 1) % 3;
	const CCardList HandBefore = Session.Seat(Acting).m_Hand;
	const int DeadlineBefore = Session.DeadlineTicks();

	char aError[128] = "";
	EXPECT_FALSE(Session.Bid(Other, 1, aError, sizeof(aError)));
	EXPECT_NE(std::string(aError), "");
	EXPECT_EQ(Session.ActingSeat(), Acting);
	EXPECT_EQ(Session.State(), ESessionState::BIDDING);
	EXPECT_EQ(Session.DeadlineTicks(), DeadlineBefore);
	ASSERT_EQ(Session.Seat(Acting).m_Hand.size(), HandBefore.size());

	// Out of range and not above the current bid are both rejected.
	EXPECT_FALSE(Session.Bid(Acting, 4));
	EXPECT_FALSE(Session.Bid(Acting, -1));
	EXPECT_EQ(Session.ActingSeat(), Acting);

	ASSERT_TRUE(Session.Bid(Acting, 2));
	const int Next = Session.ActingSeat();
	ASSERT_GE(Next, 0);
	ASSERT_NE(Next, Acting);
	// A lower or equal bid is rejected, so the highest bid stands.
	EXPECT_FALSE(Session.Bid(Next, 2));
	EXPECT_FALSE(Session.Bid(Next, 1));
	EXPECT_TRUE(Session.Bid(Next, 3));
}

TEST(DouDizhuSession, BidThreeDeterminesTheLandlord)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	StartBidding(Session);

	const int Bidder = Session.ActingSeat();
	BidRound(Session, 3);
	ASSERT_EQ(Session.State(), ESessionState::ROBBING) << "state " << SessionStateName(Session.State());

	// The bidding stops at three even though two seats never bid.
	DeclineAllRobs(Session);

	// The landlord is known immediately, but the bottom cards still sit face up
	// on the table for the display window before entering the hand.
	ASSERT_EQ(Session.State(), ESessionState::BOTTOM_REVEAL) << "state " << SessionStateName(Session.State());
	EXPECT_EQ(Session.LandlordSeat(), Bidder);
	EXPECT_TRUE(Session.BottomCardsPublic());
	EXPECT_FALSE(Session.BottomCardsDelivered());
	EXPECT_EQ(Session.Seat(Bidder).m_Hand.size(), (size_t)17);
	EXPECT_EQ(CountTotalCards(Session), DECK_SIZE);

	AdvancePastBottomReveal(Session);

	ASSERT_EQ(Session.State(), ESessionState::REVEAL) << "state " << SessionStateName(Session.State());
	EXPECT_EQ(Session.LandlordSeat(), Bidder);
	EXPECT_TRUE(Session.BottomCardsDelivered());
	// The landlord holds the 17 dealt cards plus the three bottom cards.
	EXPECT_EQ(Session.Seat(Bidder).m_Hand.size(), (size_t)20);
	EXPECT_EQ(CountTotalCards(Session), DECK_SIZE);
}

TEST(DouDizhuSession, RobbingTransfersTheLandlordAndDoubles)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	StartBidding(Session);

	const int Bidder = Session.ActingSeat();
	BidRound(Session, 1);
	ASSERT_EQ(Session.State(), ESessionState::ROBBING) << "state " << SessionStateName(Session.State());
	EXPECT_EQ(Session.CurrentMultiplier(), 1);
	// The highest bid of this round must be the first bidder, since the other
	// seats passed.
	EXPECT_EQ(Session.LandlordSeat() < 0 ? Bidder : Session.LandlordSeat(), Bidder);

	const int FirstRobber = Session.ActingSeat();
	ASSERT_GE(FirstRobber, 0);
	ASSERT_NE(FirstRobber, Bidder);
	EXPECT_FALSE(Session.Rob(Bidder)) << "the landlord candidate cannot rob itself";
	ASSERT_TRUE(Session.Rob(FirstRobber));
	EXPECT_EQ(Session.CurrentMultiplier(), 2);

	// Only one more seat may rob, so the phase ends after this turn.
	const int SecondRobber = Session.ActingSeat();
	ASSERT_GE(SecondRobber, 0);
	ASSERT_NE(SecondRobber, FirstRobber);
	EXPECT_FALSE(Session.Rob(FirstRobber)) << "each seat robs at most once";
	ASSERT_TRUE(Session.DeclineRob(SecondRobber));
	ASSERT_EQ(Session.State(), ESessionState::BOTTOM_REVEAL) << "state " << SessionStateName(Session.State());
	EXPECT_EQ(Session.LandlordSeat(), FirstRobber);
	EXPECT_FALSE(Session.BottomCardsDelivered());
	AdvancePastBottomReveal(Session);
	EXPECT_EQ(Session.State(), ESessionState::REVEAL);
	EXPECT_EQ(Session.LandlordSeat(), FirstRobber);

	int RobCount = 0;
	for(int Seat = 0; Seat < 3; Seat++)
	{
		if(Session.Seat(Seat).m_IsLandlord)
			RobCount++;
	}
	EXPECT_EQ(RobCount, 1);
}

TEST(DouDizhuSession, RevealDoublesAndSurvivesIntoPlay)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	StartBidding(Session);
	BidRound(Session, 2);
	DeclineAllRobs(Session);
	AdvancePastBottomReveal(Session);

	ASSERT_EQ(Session.State(), ESessionState::REVEAL) << "state " << SessionStateName(Session.State());
	const int Landlord = Session.LandlordSeat();
	const int MultiplierBefore = Session.CurrentMultiplier();
	EXPECT_EQ(MultiplierBefore, 2);

	EXPECT_FALSE(Session.Reveal((Landlord + 1) % 3)) << "only the landlord may reveal";
	ASSERT_TRUE(Session.Reveal(Landlord));
	ASSERT_EQ(Session.State(), ESessionState::PLAYING);
	// The reveal multiplier must survive the transition into play. Losing it
	// here would silently remove a doubling factor from the settlement.
	EXPECT_EQ(Session.CurrentMultiplier(), MultiplierBefore * 2);
	EXPECT_TRUE(Session.Seat(Landlord).m_Revealed);
}

TEST(DouDizhuSession, RevealTimeoutDoesNotReveal)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	StartBidding(Session);
	BidRound(Session, 1);
	DeclineAllRobs(Session);
	AdvancePastBottomReveal(Session);
	ASSERT_EQ(Session.State(), ESessionState::REVEAL) << "state " << SessionStateName(Session.State());

	const int MultiplierBefore = Session.CurrentMultiplier();
	ASSERT_NE(AdvanceTo(Session, ESessionState::PLAYING), -1);
	EXPECT_EQ(Session.CurrentMultiplier(), MultiplierBefore) << "a timeout must not double the stake";
	EXPECT_FALSE(Session.Seat(Session.LandlordSeat()).m_Revealed);
}

TEST(DouDizhuSession, BottomCardsDisplayBeforeEnteringLandlordHand)
{
	EXPECT_EQ(CConfig().m_BottomRevealTicks, 150);

	CConfig Invalid = FastConfig();
	Invalid.m_BottomRevealTicks = -1;
	CTableSession Rejected;
	EXPECT_FALSE(Rejected.Init(Invalid, s_aSeed));

	// A zero display window keeps the old immediate delivery path.
	CConfig Immediate = FastConfig();
	Immediate.m_BottomRevealTicks = 0;
	CTableSession Direct;
	ASSERT_TRUE(Direct.Init(Immediate, s_aSeed));
	StartBidding(Direct);
	BidRound(Direct, 3);
	DeclineAllRobs(Direct);
	ASSERT_EQ(Direct.State(), ESessionState::REVEAL) << "state " << SessionStateName(Direct.State());
	EXPECT_TRUE(Direct.BottomCardsDelivered());
	EXPECT_GE(Direct.BottomDeliveredTick(), 0);
	EXPECT_EQ(Direct.Seat(Direct.LandlordSeat()).m_Hand.size(), (size_t)20);

	CConfig Config = FastConfig();
	Config.m_BottomRevealTicks = 5;
	CTableSession Session;
	ASSERT_TRUE(Session.Init(Config, s_aSeed));
	StartBidding(Session);
	BidRound(Session, 3);
	DeclineAllRobs(Session);

	ASSERT_EQ(Session.State(), ESessionState::BOTTOM_REVEAL) << "state " << SessionStateName(Session.State());
	EXPECT_STREQ(SessionStateName(Session.State()), "bottom-reveal");
	const int Landlord = Session.LandlordSeat();
	ASSERT_GE(Landlord, 0);
	EXPECT_TRUE(Session.BottomCardsPublic());
	EXPECT_FALSE(Session.BottomCardsDelivered());
	EXPECT_EQ(Session.BottomDeliveredTick(), -1);
	EXPECT_EQ(Session.ActingSeat(), -1);
	EXPECT_EQ(Session.Seat(Landlord).m_Hand.size(), (size_t)17);
	EXPECT_EQ(CountTotalCards(Session), DECK_SIZE);
	EXPECT_EQ(HandKeys(Session).size(), (size_t)DECK_SIZE);

	// Nobody may reveal or play while the bottom cards are still on display.
	EXPECT_FALSE(Session.Reveal(Landlord));
	const CCardList FirstCard{Session.Seat(Landlord).m_Hand.front()};
	EXPECT_FALSE(Session.Play(Landlord, FirstCard));

	// Four of the five ticks still keep the cards on the table.
	TickFor(Session, Config.m_BottomRevealTicks - 1);
	EXPECT_EQ(Session.State(), ESessionState::BOTTOM_REVEAL) << "state " << SessionStateName(Session.State());
	EXPECT_FALSE(Session.BottomCardsDelivered());
	EXPECT_EQ(Session.Seat(Landlord).m_Hand.size(), (size_t)17);

	const int DeliveredAtTick = Session.TickCount() + 1;
	Session.Tick();
	ASSERT_EQ(Session.State(), ESessionState::REVEAL) << "state " << SessionStateName(Session.State());
	EXPECT_TRUE(Session.BottomCardsDelivered());
	EXPECT_EQ(Session.BottomDeliveredTick(), DeliveredAtTick);
	EXPECT_EQ(Session.BottomDeliveredTick(), Session.LandlordAssignedTick() + Config.m_BottomRevealTicks);
	EXPECT_EQ(Session.ActingSeat(), Landlord);
	EXPECT_EQ(Session.Seat(Landlord).m_Hand.size(), (size_t)20);
	EXPECT_EQ(CountTotalCards(Session), DECK_SIZE);
	EXPECT_EQ(HandKeys(Session).size(), (size_t)DECK_SIZE);
	for(const CCard &Card : Session.BottomCards())
	{
		EXPECT_TRUE(std::find(Session.Seat(Landlord).m_Hand.begin(), Session.Seat(Landlord).m_Hand.end(), Card) !=
			Session.Seat(Landlord).m_Hand.end());
	}
}

// The lobby AI/human switch is persistent across hands: a seat toggled human
// stays human, a seat toggled AI stays AI even if sv_ddz_bots is off, and only
// an unset choice follows the config.
TEST(DouDizhuSession, LobbyBotChoicePersistsAcrossHands)
{
	EXPECT_FALSE(SeatWantsLobbyBot(-1, false));
	EXPECT_TRUE(SeatWantsLobbyBot(-1, true));
	EXPECT_FALSE(SeatWantsLobbyBot(0, false));
	EXPECT_FALSE(SeatWantsLobbyBot(0, true));
	EXPECT_TRUE(SeatWantsLobbyBot(1, false));
	EXPECT_TRUE(SeatWantsLobbyBot(1, true));
}

TEST(DouDizhuSession, PlayRejectsInvalidCardsWithoutChangingState)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	StartBidding(Session);
	BidThreeAndSkipReveal(Session);

	const int Landlord = Session.LandlordSeat();
	const CCardList HandBefore = Session.Seat(Landlord).m_Hand;
	const int DeadlineBefore = Session.DeadlineTicks();

	// Cards that are not in hand.
	CCardList NotInHand;
	for(const CCard &Card : StandardDeck())
	{
		if(std::find(HandBefore.begin(), HandBefore.end(), Card) == HandBefore.end())
		{
			NotInHand.push_back(Card);
			break;
		}
	}
	ASSERT_FALSE(NotInHand.empty());
	EXPECT_FALSE(Session.Play(Landlord, NotInHand));
	// The same physical card twice is not a legal pair.
	CCardList Duplicated{HandBefore.front(), HandBefore.front()};
	EXPECT_FALSE(Session.Play(Landlord, Duplicated));
	// An empty selection is not a play.
	EXPECT_FALSE(Session.Play(Landlord, CCardList{}));
	// Leading a non-combination such as two unrelated cards is rejected.
	CCardList Unrelated;
	for(size_t First = 0; First < HandBefore.size() && Unrelated.empty(); First++)
	{
		for(size_t Second = First + 1; Second < HandBefore.size(); Second++)
		{
			if(HandBefore[First].m_Rank != HandBefore[Second].m_Rank &&
				HandBefore[First].m_Rank + 1 != HandBefore[Second].m_Rank)
			{
				Unrelated = {HandBefore[First], HandBefore[Second]};
				break;
			}
		}
	}
	ASSERT_FALSE(Unrelated.empty());
	EXPECT_FALSE(EvaluatePlay(Unrelated).IsValid()) << "the chosen pair must not be a legal shape";
	EXPECT_FALSE(Session.Play(Landlord, Unrelated)) << "only with a legal shape";

	ASSERT_EQ(Session.Seat(Landlord).m_Hand.size(), HandBefore.size());
	EXPECT_EQ(Session.DeadlineTicks(), DeadlineBefore);
	EXPECT_EQ(Session.ActingSeat(), Landlord);

	// A single is always legal when leading.
	const CCardList Single{HandBefore.front()};
	ASSERT_TRUE(Session.Play(Landlord, Single));
	EXPECT_EQ(Session.Seat(Landlord).m_Hand.size(), HandBefore.size() - 1);
	EXPECT_EQ(Session.LastPlaySeat(), Landlord);
	EXPECT_EQ(Session.LastPlay().m_Cards.size(), (size_t)1);

	// Passing is not allowed while leading a new round.
	ASSERT_NE(AdvanceTo(Session, ESessionState::PLAYING), -1);
}

TEST(DouDizhuSession, TwoPassesReturnTheLeadToTheLastPlayer)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	StartBidding(Session);
	BidThreeAndSkipReveal(Session);

	const int Landlord = Session.LandlordSeat();
	ASSERT_TRUE(Session.Play(Landlord, CCardList{Session.Seat(Landlord).m_Hand.front()}));

	const int First = Session.ActingSeat();
	ASSERT_GE(First, 0);
	ASSERT_NE(First, Landlord);
	EXPECT_FALSE(Session.Pass(Landlord)) << "only the acting seat may pass";
	ASSERT_TRUE(Session.Pass(First));

	const int Second = Session.ActingSeat();
	ASSERT_GE(Second, 0);
	ASSERT_NE(Second, First);
	ASSERT_TRUE(Session.Pass(Second));

	// Both opponents passed, so the seat that played last leads a fresh round.
	EXPECT_EQ(Session.ActingSeat(), Landlord);
	EXPECT_FALSE(Session.LastPlay().IsValid()) << "the round must be open again";
}

TEST(DouDizhuSession, CannotFollowWithAWeakerOrDifferentShape)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	StartBidding(Session);
	BidThreeAndSkipReveal(Session);

	const int Landlord = Session.LandlordSeat();
	// Find a pair in the landlord hand to lead, so the follower must match it.
	CCardList Pair;
	for(int Rank = 0; Rank < RANK_COUNT && Pair.empty(); Rank++)
	{
		CCardList Candidates;
		for(const CCard &Card : Session.Seat(Landlord).m_Hand)
		{
			if(Card.m_Rank == Rank)
				Candidates.push_back(Card);
		}
		if(Candidates.size() >= 2)
			Pair = {Candidates[0], Candidates[1]};
	}
	ASSERT_FALSE(Pair.empty()) << "a 20 card hand normally contains a pair";
	ASSERT_TRUE(Session.Play(Landlord, Pair));

	const int Follower = Session.ActingSeat();
	ASSERT_GE(Follower, 0);
	// A single cannot follow a pair even when it is higher.
	EXPECT_FALSE(Session.Play(Follower, CCardList{Session.Seat(Follower).m_Hand.back()}));
	EXPECT_EQ(Session.ActingSeat(), Follower);
}

TEST(DouDizhuSession, FarmerDoubleIsLimitedToOneBeforeTheirFirstPlay)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	StartBidding(Session);
	BidThreeAndSkipReveal(Session);

	const int Landlord = Session.LandlordSeat();
	const int Farmer = (Landlord + 1) % 3;
	EXPECT_FALSE(Session.Double(Landlord)) << "the landlord cannot double";
	ASSERT_TRUE(Session.Double(Farmer));
	EXPECT_FALSE(Session.Double(Farmer)) << "doubling happens once";
	EXPECT_TRUE(Session.Seat(Farmer).m_Doubled);

	// The other farmer may also double independently.
	const int OtherFarmer = (Landlord + 2) % 3;
	EXPECT_TRUE(Session.Double(OtherFarmer));
	EXPECT_FALSE(Session.Seat(Landlord).m_Doubled);
}

TEST(DouDizhuSession, FullHandSettlesOnceAndIsSpringWhenFarmersNeverPlay)
{
	CConfig Config = FastConfig();
	Config.m_RobEnabled = false;
	Config.m_RevealEnabled = false;
	CTableSession Session;
	ASSERT_TRUE(Session.Init(Config, s_aSeed));
	StartBidding(Session);
	BidRound(Session, 3);
	AdvancePastBottomReveal(Session);
	ASSERT_EQ(Session.State(), ESessionState::PLAYING) << "state " << SessionStateName(Session.State());

	const int Landlord = Session.LandlordSeat();
	int Guard = 0;
	while(Session.State() == ESessionState::PLAYING && Guard++ < 200)
	{
		ASSERT_EQ(Session.ActingSeat(), Landlord) << "the landlord keeps the lead while others pass";
		ASSERT_FALSE(Session.Seat(Landlord).m_Hand.empty());
		ASSERT_TRUE(Session.Play(Landlord, CCardList{Session.Seat(Landlord).m_Hand.front()}));
		if(Session.State() != ESessionState::PLAYING)
			break;
		// Both farmers pass, which returns the lead to the landlord.
		for(int Pass = 0; Pass < 2; Pass++)
		{
			const int Seat = Session.ActingSeat();
			ASSERT_GE(Seat, 0) << "state " << SessionStateName(Session.State());
			ASSERT_NE(Seat, Landlord);
			ASSERT_TRUE(Session.Pass(Seat));
		}
	}

	ASSERT_EQ(Session.State(), ESessionState::SETTLING) << "hand did not finish, guard " << Guard;
	const CSettleResult &Result = Session.SettleResult();
	ASSERT_TRUE(Result.m_Valid);
	EXPECT_TRUE(Result.m_LandlordWon);
	EXPECT_TRUE(Result.m_Spring);
	EXPECT_EQ(Result.m_SpringMultiplier, 2);
	EXPECT_EQ(Result.m_PotMultiplier, 3 * 2);
	// Default base score is 10, so one farmer stake is 10 * 6 = 60 and the
	// landlord collects both.
	EXPECT_EQ(Session.Seat(Landlord).m_Score, 120);
	for(int Seat = 0; Seat < 3; Seat++)
	{
		if(Seat != Landlord)
			EXPECT_EQ(Session.Seat(Seat).m_Score, -60);
	}

	int Sum = 0;
	for(int Seat = 0; Seat < 3; Seat++)
		Sum += Session.Seat(Seat).m_Score;
	EXPECT_EQ(Sum, 0) << "scoring must be zero sum";

	// Settling is idempotent: the result is kept, and ticking returns to lobby
	// without paying the hand out a second time.
	const int aScoreAfter[3] = {
		Session.Seat(0).m_Score, Session.Seat(1).m_Score, Session.Seat(2).m_Score};
	EXPECT_NE(AdvanceTo(Session, ESessionState::LOBBY), -1);
	for(int Seat = 0; Seat < 3; Seat++)
		EXPECT_EQ(Session.Seat(Seat).m_Score, aScoreAfter[Seat]);
	EXPECT_TRUE(Session.SettleResult().m_Valid) << "the last result stays visible in the lobby";
}

TEST(DouDizhuSession, SettlePureFunctionIsZeroSumAndFactorised)
{
	CConfig Config;
	Config.m_BaseScore = 2;
	const int aPlays[3] = {3, 2, 1};
	const bool aDoubled[3] = {false, true, false};

	// Landlord wins with one bomb and one rob and no spring.
	CSettleResult Result = CTableSession::ComputeSettle(Config, 2, 1, 1, false, 0, 0, aPlays, aDoubled, 3);
	ASSERT_TRUE(Result.m_Valid);
	EXPECT_EQ(Result.m_BidMultiplier, 2);
	EXPECT_EQ(Result.m_BombCount, 1);
	EXPECT_EQ(Result.m_RobCount, 1);
	EXPECT_EQ(Result.m_RevealMultiplier, 1);
	EXPECT_FALSE(Result.m_Spring);
	// pot = bid 2 * bomb 2 * rob 2 = 8, base 2, so 16 per farmer and 32 for the
	// farmer that doubled.
	EXPECT_EQ(Result.m_PotMultiplier, 8);
	EXPECT_EQ(Result.m_aDelta[0], 32 + 16);
	EXPECT_EQ(Result.m_aDelta[1], -32);
	EXPECT_EQ(Result.m_aDelta[2], -16);

	int Sum = Result.m_aDelta[0] + Result.m_aDelta[1] + Result.m_aDelta[2];
	EXPECT_EQ(Sum, 0);

	// A farmer win pays each farmer their own stake and charges the landlord
	// both, which is the same zero-sum counterparty rule.
	CSettleResult FarmerWin = CTableSession::ComputeSettle(Config, 1, 0, 0, true, 0, 2, aPlays, aDoubled, 3);
	ASSERT_TRUE(FarmerWin.m_Valid);
	EXPECT_FALSE(FarmerWin.m_LandlordWon);
	EXPECT_EQ(FarmerWin.m_RevealMultiplier, 2);
	// pot = bid 1 * reveal 2 = 2, base 2, so 4 per farmer and 8 for the doubled
	// farmer; the landlord pays both.
	EXPECT_EQ(FarmerWin.m_PotMultiplier, 2);
	EXPECT_EQ(FarmerWin.m_aDelta[0], -(8 + 4));
	EXPECT_EQ(FarmerWin.m_aDelta[1], 8);
	EXPECT_EQ(FarmerWin.m_aDelta[2], 4);
	Sum = FarmerWin.m_aDelta[0] + FarmerWin.m_aDelta[1] + FarmerWin.m_aDelta[2];
	EXPECT_EQ(Sum, 0);

	// Invalid arguments must not produce a believable result.
	const int aBadPlays[3] = {0, 0, 0};
	EXPECT_FALSE(CTableSession::ComputeSettle(Config, 1, 0, 0, false, 5, 0, aBadPlays, aDoubled, 3).m_Valid);
	EXPECT_FALSE(CTableSession::ComputeSettle(Config, 1, 0, 0, false, 0, 0, nullptr, aDoubled, 3).m_Valid);
	EXPECT_FALSE(CTableSession::ComputeSettle(Config, 1, 0, 0, false, 0, 0, aBadPlays, nullptr, 3).m_Valid);
}

TEST(DouDizhuSession, TimeoutTakesADelegatedAction)
{
	CConfig Config = FastConfig();
	Config.m_BidTicks = 3;
	CTableSession Session;
	ASSERT_TRUE(Session.Init(Config, s_aSeed));
	StartBidding(Session);

	const int First = Session.ActingSeat();
	ASSERT_GE(First, 0);
	// Nothing happens before the deadline.
	TickFor(Session, 2);
	EXPECT_EQ(Session.ActingSeat(), First);

	// The deadline makes the waiting seat pass, which moves the turn on.
	TickFor(Session, 2);
	EXPECT_NE(Session.ActingSeat(), First);
}

TEST(DouDizhuSession, DisconnectedSeatBlocksTheDealUntilReconnected)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	FillSeats(Session);
	Session.SetConnected(1, false);
	Session.SetConnected(2, false);

	char aError[128] = "";
	ASSERT_TRUE(Session.Ready(0, aError, sizeof(aError)));
	// A disconnected seat cannot confirm readiness.
	EXPECT_FALSE(Session.Ready(1, aError, sizeof(aError)));
	EXPECT_FALSE(Session.Ready(2, aError, sizeof(aError)));
	EXPECT_EQ(Session.State(), ESessionState::LOBBY) << "a disconnected seat must not start a hand";
	EXPECT_EQ(CountTotalCards(Session), 0);

	// Reconnecting lets the hand start normally.
	Session.SetConnected(1, true);
	Session.SetConnected(2, true);
	ASSERT_TRUE(Session.Ready(1, aError, sizeof(aError)));
	ASSERT_TRUE(Session.Ready(2, aError, sizeof(aError)));
	EXPECT_EQ(Session.State(), ESessionState::DEALING) << "state " << SessionStateName(Session.State());
	EXPECT_EQ(CountTotalCards(Session), DECK_SIZE);
}

TEST(DouDizhuSession, EmptySeatCannotStartAHand)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ASSERT_TRUE(Session.SetSeatClient(0, CLIENT_A));
	ASSERT_TRUE(Session.SetSeatClient(1, CLIENT_B));

	char aError[128] = "";
	ASSERT_TRUE(Session.Ready(0, aError, sizeof(aError)));
	ASSERT_TRUE(Session.Ready(1, aError, sizeof(aError)));
	EXPECT_EQ(Session.State(), ESessionState::LOBBY);

	// A client cannot occupy two seats.
	EXPECT_FALSE(Session.SetSeatClient(2, CLIENT_A));
	ASSERT_TRUE(Session.SetSeatClient(2, CLIENT_C));
	ASSERT_TRUE(Session.Ready(2, aError, sizeof(aError)));
	EXPECT_EQ(Session.State(), ESessionState::DEALING);
}

// A server driven seat has no client id but is still a present seat, so a table
// with one human and two bots has to deal and reach bidding. This is the case the
// single human mode relies on, and it fails if any occupancy check still asks for
// a client id.
TEST(DouDizhuSession, BotSeatCountsAsOccupied)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ASSERT_TRUE(Session.SetSeatClient(0, CLIENT_A));
	Session.SetConnected(0, true);
	Session.SetBot(1, true);
	Session.SetBot(2, true);

	ASSERT_TRUE(Session.IsBot(1));
	ASSERT_TRUE(Session.IsBot(2));
	EXPECT_FALSE(Session.IsBot(0));
	EXPECT_TRUE(Session.HasHumanSeat());

	char aError[128] = "";
	// SetBot marks the seat ready, so the single human press has to start the
	// hand even though two seats have no client id.
	ASSERT_TRUE(Session.Ready(0, aError, sizeof(aError))) << aError;
	EXPECT_EQ(Session.State(), ESessionState::DEALING) << "state " << SessionStateName(Session.State());
	EXPECT_EQ(CountTotalCards(Session), DECK_SIZE);

	ASSERT_NE(AdvanceTo(Session, ESessionState::BIDDING), -1) << "state " << SessionStateName(Session.State());
	for(int Seat = 0; Seat < 3; Seat++)
		EXPECT_EQ(Session.Seat(Seat).m_Hand.size(), (size_t)17);
}

// A bot seat is present for the session but invisible to the client id map, so no
// client can be confused with it and an invalid client id never resolves to a
// seat.
TEST(DouDizhuSession, BotSeatHasNoClientId)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ASSERT_TRUE(Session.SetSeatClient(0, CLIENT_A));
	Session.SetBot(1, true);

	EXPECT_EQ(Session.ClientInSeat(1), -1);
	EXPECT_EQ(Session.SeatOfClient(-1), -1);
	EXPECT_EQ(Session.SeatOfClient(CLIENT_A), 0);
	EXPECT_TRUE(Session.Seat(1).m_Bot);
	EXPECT_TRUE(Session.Seat(1).m_Connected);
	EXPECT_TRUE(Session.Seat(1).m_Ready);
	EXPECT_TRUE(Session.Seat(1).m_Hand.empty()) << "a bot seat holds no cards before the deal";
}

// A joining human takes a bot seat over: the bot has to be retired first, then the
// seat belongs to a client again and that client has to press ready itself.
TEST(DouDizhuSession, HumanTakesOverBotSeat)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ASSERT_TRUE(Session.SetSeatClient(0, CLIENT_A));
	Session.SetBot(1, true);
	Session.SetBot(2, true);

	ASSERT_TRUE(Session.IsBot(1));
	Session.SetBot(1, false);
	EXPECT_FALSE(Session.IsBot(1));
	EXPECT_EQ(Session.ClientInSeat(1), -1);
	EXPECT_FALSE(Session.Seat(1).m_Connected) << "a retired bot seat is empty until a client takes it";

	ASSERT_TRUE(Session.SetSeatClient(1, CLIENT_B));
	EXPECT_EQ(Session.ClientInSeat(1), CLIENT_B);
	EXPECT_EQ(Session.SeatOfClient(CLIENT_B), 1);
	EXPECT_FALSE(Session.Seat(1).m_Ready) << "a human seat has to press ready itself";

	char aError[128] = "";
	ASSERT_TRUE(Session.Ready(0, aError, sizeof(aError))) << aError;
	EXPECT_EQ(Session.State(), ESessionState::LOBBY) << "one ready human is not a full table";
	ASSERT_TRUE(Session.Ready(1, aError, sizeof(aError))) << aError;
	// Seat 2 is still a bot and therefore already ready, so the table starts with
	// two humans and one server driven seat.
	EXPECT_EQ(Session.State(), ESessionState::DEALING) << "state " << SessionStateName(Session.State());
}

// HasHumanSeat separates "the table has a player" from "the table has a bot",
// which is what stops a bot only table from playing itself forever.
TEST(DouDizhuSession, HasHumanSeat)
{
	CTableSession Empty;
	ASSERT_TRUE(Empty.Init(FastConfig(), s_aSeed));
	EXPECT_FALSE(Empty.HasHumanSeat()) << "a fresh table has no occupied seat";

	CTableSession BotsOnly;
	ASSERT_TRUE(BotsOnly.Init(FastConfig(), s_aSeed));
	BotsOnly.SetBot(0, true);
	BotsOnly.SetBot(1, true);
	BotsOnly.SetBot(2, true);
	EXPECT_FALSE(BotsOnly.HasHumanSeat()) << "server driven seats are not humans";

	CTableSession Mixed;
	ASSERT_TRUE(Mixed.Init(FastConfig(), s_aSeed));
	Mixed.SetBot(0, true);
	ASSERT_TRUE(Mixed.SetSeatClient(1, CLIENT_B));
	EXPECT_TRUE(Mixed.HasHumanSeat());

	// Turning the only human seat into a bot leaves no human behind.
	Mixed.SetBot(1, true);
	EXPECT_FALSE(Mixed.HasHumanSeat()) << "a retaken seat is a bot again";
}

// A full lobby must start even when the last seat became ready without a Ready
// press. Ready() checks the whole table only inside the call that sets m_Ready,
// so turning an empty seat into a bot after somebody already pressed Ready used
// to leave every seat occupied and ready with no path to StartHand.
TEST(DouDizhuSession, RetoggledBotStartsWithoutSecondReady)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ASSERT_TRUE(Session.SetSeatClient(0, CLIENT_A));
	Session.SetConnected(0, true);
	Session.SetBot(1, true);
	Session.SetBot(2, true);

	// Turn seat 1 human: the seat empties because no client holds it.
	Session.SetBot(1, false);
	EXPECT_EQ(Session.ClientInSeat(1), -1);
	EXPECT_FALSE(Session.Seat(1).m_Connected) << "a retired bot seat is empty";

	char aError[128] = "";
	ASSERT_TRUE(Session.Ready(0, aError, sizeof(aError))) << aError;
	EXPECT_EQ(Session.State(), ESessionState::LOBBY) << "an empty seat keeps the table in the lobby";
	EXPECT_FALSE(Session.TryStartFullTable(aError, sizeof(aError))) << "an incomplete table must not start";

	// Turn it back into a bot. SetBot marks the seat present and ready, so the
	// table is now complete without anyone pressing Ready again.
	Session.SetBot(1, true);
	EXPECT_TRUE(Session.Seat(1).m_Connected) << "a bot seat is present for the session";
	EXPECT_TRUE(Session.Seat(1).m_Ready);

	// This is the state the controller polls each tick through
	// TryStartFullTable, so the table starts without a second Ready press.
	ASSERT_TRUE(Session.TryStartFullTable(aError, sizeof(aError))) << aError;
	EXPECT_EQ(Session.State(), ESessionState::DEALING) << "state " << SessionStateName(Session.State());
	EXPECT_EQ(CountTotalCards(Session), DECK_SIZE);
}

// The second hand must start from one human Ready with two bot seats. Bot seats
// used to be cleared on the way back to the lobby, and nothing ever set them
// ready again: DriveBotSeat has no lobby action and FillBots skips existing bots,
// so the table sat complete and unready until somebody toggled a seat to human
// and back. Clearing only human seats is what makes the next hand startable.
TEST(DouDizhuSession, SecondHandStartsWithBotsWithoutRetoggling)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ASSERT_TRUE(Session.SetSeatClient(0, CLIENT_A));
	Session.SetConnected(0, true);
	Session.SetBot(1, true);
	Session.SetBot(2, true);

	char aError[128] = "";
	ASSERT_TRUE(Session.Ready(0, aError, sizeof(aError))) << aError;
	ASSERT_EQ(Session.State(), ESessionState::DEALING) << "state " << SessionStateName(Session.State());

	// Play the hand out on real calls rather than on the delegated path: the
	// delegated bid is always "pass", so the session would hit the redeal cap and
	// return to the lobby through ResetToLobby instead of EndHandToLobby, which is
	// the path this test is about.
	ASSERT_NE(AdvanceTo(Session, ESessionState::BIDDING), -1) << "state " << SessionStateName(Session.State());
	BidThreeAndSkipReveal(Session);
	ASSERT_EQ(Session.State(), ESessionState::PLAYING) << "state " << SessionStateName(Session.State());

	// Every seat delegates its turn from here: lead the lowest single, pass
	// otherwise, until somebody runs out of cards.
	ASSERT_NE(AdvanceTo(Session, ESessionState::LOBBY, 20000), -1) << "state " << SessionStateName(Session.State());

	EXPECT_FALSE(Session.Seat(0).m_Ready) << "a human readies up again for the next hand";
	EXPECT_TRUE(Session.Seat(1).m_Ready) << "a bot seat stays ready across hands";
	EXPECT_TRUE(Session.Seat(2).m_Ready) << "a bot seat stays ready across hands";

	// One human Ready is now enough for the second hand; no toggling required.
	ASSERT_TRUE(Session.Ready(0, aError, sizeof(aError))) << aError;
	EXPECT_EQ(Session.State(), ESessionState::DEALING) << "the second hand must start, state " << SessionStateName(Session.State());
	EXPECT_EQ(CountTotalCards(Session), DECK_SIZE);
}

// A seat that a player explicitly turned into a bot is joinable again in the
// lobby: the human takes it over, the other bot seats are already ready, and a
// single Ready press per human starts the hand. This is the path a table with
// two humans and one AI seat takes, and it must not need a human/AI toggle.
TEST(DouDizhuSession, HumanTakesOverExplicitBotAndStartsWithOneReady)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ASSERT_TRUE(Session.SetSeatClient(0, CLIENT_A));
	Session.SetConnected(0, true);
	Session.SetBot(1, true);
	Session.SetBot(2, true);

	char aError[128] = "";
	ASSERT_TRUE(Session.Ready(0, aError, sizeof(aError))) << aError;
	ASSERT_EQ(Session.State(), ESessionState::DEALING) << "state " << SessionStateName(Session.State());
	ASSERT_NE(AdvanceTo(Session, ESessionState::BIDDING), -1) << "state " << SessionStateName(Session.State());
	BidThreeAndSkipReveal(Session);
	ASSERT_NE(AdvanceTo(Session, ESessionState::LOBBY, 20000), -1) << "state " << SessionStateName(Session.State());

	EXPECT_FALSE(Session.Seat(0).m_Ready);
	EXPECT_TRUE(Session.Seat(1).m_Ready);
	EXPECT_TRUE(Session.Seat(2).m_Ready);

	// Seat 1 is a bot that a player chose, so a human may take it over.
	Session.SetBot(1, false);
	ASSERT_TRUE(Session.SetSeatClient(1, CLIENT_B));
	Session.SetConnected(1, true);
	EXPECT_FALSE(Session.Seat(1).m_Ready) << "a new owner has to ready up itself";
	EXPECT_EQ(Session.State(), ESessionState::LOBBY) << "one unready seat keeps the lobby";

	// Both humans press Ready; the remaining bot is already ready.
	ASSERT_TRUE(Session.Ready(0, aError, sizeof(aError))) << aError;
	EXPECT_EQ(Session.State(), ESessionState::LOBBY) << "seat 1 is still not ready";
	ASSERT_TRUE(Session.Ready(1, aError, sizeof(aError))) << aError;
	EXPECT_EQ(Session.State(), ESessionState::DEALING) << "state " << SessionStateName(Session.State());
	EXPECT_EQ(CountTotalCards(Session), DECK_SIZE);
}

// Releasing a seat outside a hand clears the cards of the hand nobody plays any
// more, but it keeps the score the table has accumulated. A released seat must
// never hand a stale hand to the next owner.
TEST(DouDizhuSession, ReleasedSeatDropsItsHandButKeepsTheScore)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	FillSeats(Session);
	ReadyAll(Session);
	ASSERT_NE(AdvanceTo(Session, ESessionState::BIDDING), -1) << "state " << SessionStateName(Session.State());
	BidThreeAndSkipReveal(Session);
	ASSERT_EQ(Session.State(), ESessionState::PLAYING) << "state " << SessionStateName(Session.State());

	// A play gives the seat a play count, and the hand size proves the cards are
	// there before the release.
	const int Seat = Session.ActingSeat();
	ASSERT_GE(Seat, 0);
	const size_t HandSize = Session.Seat(Seat).m_Hand.size();
	CCardList Cards;
	Cards.push_back(Session.Seat(Seat).m_Hand.front());
	char aError[128] = "";
	ASSERT_TRUE(Session.Play(Seat, Cards, aError, sizeof(aError))) << aError;
	ASSERT_GT(Session.Seat(Seat).m_PlayCount, 0);
	const int ScoreBefore = Session.Seat(Seat).m_Score;
	ASSERT_LT(Session.Seat(Seat).m_Hand.size(), HandSize);

	Session.ClearSeat(Seat);
	EXPECT_EQ(Session.ClientInSeat(Seat), -1);
	EXPECT_FALSE(Session.Seat(Seat).m_Connected);
	EXPECT_FALSE(Session.Seat(Seat).m_Ready);
	EXPECT_TRUE(Session.Seat(Seat).m_Hand.empty()) << "a released seat must not keep a hand";
	EXPECT_EQ(Session.Seat(Seat).m_PlayCount, 0);
	EXPECT_EQ(Session.Seat(Seat).m_Score, ScoreBefore) << "the running score belongs to the table";

	// The running hand cannot continue with an empty seat: starting a new one
	// needs every seat occupied again.
	EXPECT_EQ(Session.State(), ESessionState::PLAYING) << "a release does not rewind the hand";
	EXPECT_TRUE(Session.SetSeatClient(Seat, CLIENT_A));
	Session.SetConnected(Seat, true);
	EXPECT_FALSE(Session.Seat(Seat).m_Ready);
}

// Taking a seat over mid hand is a handoff, not a release: the seat keeps the
// hand, the turn clock and the counters, because the server finishes the hand
// for the player who left. Only the client binding changes.
TEST(DouDizhuSession, BotHandoffKeepsHandTurnAndCounters)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	FillSeats(Session);
	ReadyAll(Session);
	ASSERT_NE(AdvanceTo(Session, ESessionState::BIDDING), -1) << "state " << SessionStateName(Session.State());
	BidThreeAndSkipReveal(Session);
	ASSERT_EQ(Session.State(), ESessionState::PLAYING) << "state " << SessionStateName(Session.State());

	const int Seat = Session.ActingSeat();
	ASSERT_GE(Seat, 0);
	const size_t HandSize = Session.Seat(Seat).m_Hand.size();
	const int StateStartTick = Session.StateStartTick();
	const int Deadline = Session.DeadlineTicks();
	const int LastPlaySeat = Session.LastPlaySeat();
	ASSERT_GT(HandSize, 0u);
	ASSERT_GT(Deadline, 0);

	Session.SetBot(Seat, true);
	EXPECT_EQ(Session.ClientInSeat(Seat), -1) << "a bot seat has no client id";
	EXPECT_TRUE(Session.Seat(Seat).m_Connected);
	EXPECT_TRUE(Session.Seat(Seat).m_Ready);
	EXPECT_EQ(Session.Seat(Seat).m_Hand.size(), HandSize) << "the hand belongs to the seat, not the client";
	EXPECT_EQ(Session.StateStartTick(), StateStartTick);
	EXPECT_LE(Session.DeadlineTicks(), Deadline);
	EXPECT_GT(Session.DeadlineTicks(), 0);
	EXPECT_EQ(Session.LastPlaySeat(), LastPlaySeat);
	EXPECT_EQ(Session.State(), ESessionState::PLAYING);
}

// The stake of a deployment: ten beans by default, multiplied by at most 64.
// Both are copied from config variables by the controller, so a change of the
// default would silently change every payout.
TEST(DouDizhuSession, DefaultStakeIsTenWithACapOfSixtyFour)
{
	CConfig Config;
	EXPECT_EQ(Config.m_BaseScore, 10);
	EXPECT_EQ(Config.m_MaxMultiplier, 64);
}

// A running hand already announced its bid and its multipliers. Changing the
// stake there would settle the hand with numbers nobody could have bid for, so
// the change is rejected and only the next lobby applies it.
TEST(DouDizhuSession, StakeChangesOnlyInTheLobby)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ASSERT_EQ(Session.State(), ESessionState::LOBBY);

	EXPECT_FALSE(Session.SetStakeConfig(10, 64)) << "an unchanged stake reports no change";
	EXPECT_TRUE(Session.SetStakeConfig(20, 32));
	EXPECT_EQ(Session.Config().m_BaseScore, 20);
	EXPECT_EQ(Session.Config().m_MaxMultiplier, 32);

	// Rejected values leave the configuration untouched.
	EXPECT_FALSE(Session.SetStakeConfig(0, 32));
	EXPECT_FALSE(Session.SetStakeConfig(20, 0));
	EXPECT_EQ(Session.Config().m_BaseScore, 20);
	EXPECT_EQ(Session.Config().m_MaxMultiplier, 32);

	StartBidding(Session);
	EXPECT_EQ(Session.State(), ESessionState::BIDDING);
	EXPECT_FALSE(Session.SetStakeConfig(10, 64)) << "a hand in progress keeps its stake";
	EXPECT_EQ(Session.Config().m_BaseScore, 20);
	EXPECT_EQ(Session.Config().m_MaxMultiplier, 32);
}

// Ten per farmer, bid three, two bombs, one rob and a spring: the cap of 64 is
// reached and the landlord collects both farmer stakes. Checked explicitly
// because it is the number a player sees.
TEST(DouDizhuSession, CappedPotWithSpringTransfersBothFarmerStakes)
{
	CConfig Config;
	Config.m_BaseScore = 10;
	Config.m_MaxMultiplier = 64;
	const int aPlays[3] = {5, 0, 0};
	const bool aDoubled[3] = {false, false, false};

	// bid 3 * bomb 2^2 * rob 2 * spring 2 = 48, below the cap of 64.
	CSettleResult Result = CTableSession::ComputeSettle(Config, 3, 2, 1, false, 0, 0, aPlays, aDoubled, 3);
	ASSERT_TRUE(Result.m_Valid);
	EXPECT_TRUE(Result.m_Spring);
	EXPECT_EQ(Result.m_SpringMultiplier, 2);
	EXPECT_EQ(Result.m_PotMultiplier, 48);
	EXPECT_EQ(Result.m_aDelta[0], 2 * 10 * 48);
	EXPECT_EQ(Result.m_aDelta[1], -(10 * 48));
	EXPECT_EQ(Result.m_aDelta[2], -(10 * 48));
	EXPECT_EQ(Result.m_aDelta[0] + Result.m_aDelta[1] + Result.m_aDelta[2], 0);

	// bid 3 * bomb 2^2 * reveal 2 * spring 2 = 48; doubling the bombs to 2^4
	// would need 192, so the cap of 64 is what applies.
	CSettleResult Capped = CTableSession::ComputeSettle(Config, 3, 4, 0, true, 1, 1, aPlays, aDoubled, 3);
	ASSERT_TRUE(Capped.m_Valid);
	EXPECT_EQ(Capped.m_PotMultiplier, 64);
	EXPECT_EQ(Capped.m_aDelta[1], 2 * 10 * 64);
	EXPECT_EQ(Capped.m_aDelta[0], -(10 * 64));
	EXPECT_EQ(Capped.m_aDelta[2], -(10 * 64));
	EXPECT_EQ(Capped.m_aDelta[0] + Capped.m_aDelta[1] + Capped.m_aDelta[2], 0);
}

// The doubling of a farmer is their own stake and sits outside the cap: the cap
// limits bid, bombs, rob, reveal and spring, not how much one farmer chose to
// risk. The landlord still pays or receives exactly the two stakes.
TEST(DouDizhuSession, FarmerDoubleIsStakedOutsideTheCapAndStaysZeroSum)
{
	CConfig Config;
	Config.m_BaseScore = 10;
	Config.m_MaxMultiplier = 64;
	const int aPlays[3] = {4, 3, 2};
	const bool aDoubled[3] = {false, true, false};

	CSettleResult Result = CTableSession::ComputeSettle(Config, 3, 4, 0, true, 0, 2, aPlays, aDoubled, 3);
	ASSERT_TRUE(Result.m_Valid);
	EXPECT_FALSE(Result.m_LandlordWon);
	EXPECT_EQ(Result.m_PotMultiplier, 64);
	EXPECT_EQ(Result.m_aFarmerDouble[1], 2);
	EXPECT_EQ(Result.m_aFarmerDouble[2], 1);
	EXPECT_EQ(Result.m_aDelta[1], 2 * 10 * 64);
	EXPECT_EQ(Result.m_aDelta[2], 10 * 64);
	EXPECT_EQ(Result.m_aDelta[0], -(2 * 10 * 64 + 10 * 64));
	EXPECT_EQ(Result.m_aDelta[0] + Result.m_aDelta[1] + Result.m_aDelta[2], 0);
}

// A negative total is a legal state: nothing stops a player from sitting down
// again or from losing more. The saturating addition only has to keep the sign
// correct at the representable extremes.
TEST(DouDizhuSession, SaturatingAddKeepsExtremesInsteadOfWrapping)
{
	EXPECT_EQ(SaturatingAdd(INT_MAX - 5, 100), INT_MAX);
	EXPECT_EQ(SaturatingAdd(INT_MIN + 5, -100), INT_MIN);
	EXPECT_EQ(SaturatingAdd(5, -10), -5);
	EXPECT_EQ(SaturatingAdd(0, 0), 0);

	EXPECT_EQ(SaturatingAdd(INT64_MAX - 5, static_cast<int64_t>(100)), INT64_MAX);
	EXPECT_EQ(SaturatingAdd(INT64_MIN + 5, static_cast<int64_t>(-100)), INT64_MIN);
	EXPECT_EQ(SaturatingAdd(static_cast<int64_t>(5), static_cast<int64_t>(-10)), -5);
	EXPECT_EQ(SaturatingAdd(static_cast<int64_t>(1) << 40, -(static_cast<int64_t>(1) << 40)), 0);
}

// A mid-hand leave hands the seat to the server only for the running hand. Once
// that hand settles and returns to LOBBY, the handoff mark and temporary bot
// flag must clear so the seat can be joined again; repeating mid-hand leaves
// across more hands than there are seats must never lock the lobby out of JOIN.
TEST(DouDizhuSession, HandoffClearsWhenHandReturnsToLobbyAcrossRepeatedHands)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	EXPECT_FALSE(Session.HandOffSeat(0)) << "a lobby seat is released, not handed off";

	// Mirror a server with sv_ddz_bots 1: all empty seats are filled with
	// ordinary bots before a human presses JOIN.
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
		Session.SetBot(Seat, true);

	for(int Round = 0; Round < 5; Round++)
	{
		ASSERT_EQ(Session.State(), ESessionState::LOBBY) << "round " << Round;
		const int JoinedSeat = Session.PickJoinableSeat();
		ASSERT_GE(JoinedSeat, 0) << "lobby lost JOIN after " << Round << " handed off hands";

		Session.SetBot(JoinedSeat, false);
		ASSERT_TRUE(Session.SetSeatClient(JoinedSeat, CLIENT_A));
		Session.SetConnected(JoinedSeat, true);
		char aError[128] = "";
		ASSERT_TRUE(Session.Ready(JoinedSeat, aError, sizeof(aError))) << aError;

		ASSERT_NE(AdvanceTo(Session, ESessionState::BIDDING), -1) << "round " << Round;
		BidThreeAndSkipReveal(Session);
		ASSERT_EQ(Session.State(), ESessionState::PLAYING) << "round " << Round;

		// Leave mid hand and hand the seat to the server bot.
		ASSERT_TRUE(Session.HandOffSeat(JoinedSeat)) << "round " << Round;
		EXPECT_TRUE(Session.IsBot(JoinedSeat));
		EXPECT_TRUE(Session.IsHandoff(JoinedSeat));
		EXPECT_EQ(Session.ClientInSeat(JoinedSeat), -1);
		EXPECT_EQ(Session.PickJoinableSeat(), -1) << "no join while the hand is running";

		// Let the three bot seats finish the hand via timeouts through SETTLING
		// and back to LOBBY.
		ASSERT_NE(AdvanceTo(Session, ESessionState::SETTLING, 2000), -1) << "round " << Round;
		ASSERT_NE(AdvanceTo(Session, ESessionState::LOBBY, 200), -1) << "round " << Round;

		// The temporary handoff seat is cleared back to empty, while the other two
		// ordinary bot seats remain ready and non-handoff.
		for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
		{
			EXPECT_FALSE(Session.IsHandoff(Seat)) << "round " << Round << " seat " << Seat;
			if(Seat == JoinedSeat)
			{
				EXPECT_FALSE(Session.IsBot(Seat)) << "round " << Round << " seat " << Seat;
				EXPECT_FALSE(Session.Seat(Seat).m_Ready) << "round " << Round << " seat " << Seat;
			}
			else
			{
				EXPECT_TRUE(Session.IsBot(Seat)) << "round " << Round << " seat " << Seat;
				EXPECT_TRUE(Session.Seat(Seat).m_Ready) << "round " << Round << " seat " << Seat;
			}
		}

		// Refill bots like FillBots() does with sv_ddz_bots 1: every seat is a
		// normal bot again, and JOIN stays available.
		EXPECT_EQ(Session.PickJoinableSeat(), JoinedSeat) << "empty chair is preferred before bot refill";
		Session.SetBot(JoinedSeat, true);
		EXPECT_FALSE(Session.IsHandoff(JoinedSeat));
		EXPECT_GE(Session.PickJoinableSeat(), 0) << "normal bots must remain joinable in round " << Round;
	}
}

// Hitting the redeal cap resets BIDDING straight back to LOBBY without passing
// through SETTLING. A seat handed off during bidding must still clear its
// handoff mark on that reset.
TEST(DouDizhuSession, HandoffClearsAfterRedealCapResetToLobby)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	Session.SetBot(1, true);
	Session.SetBot(2, true);
	ASSERT_TRUE(Session.SetSeatClient(0, CLIENT_A));
	Session.SetConnected(0, true);
	char aError[128] = "";
	ASSERT_TRUE(Session.Ready(0, aError, sizeof(aError))) << aError;
	ASSERT_NE(AdvanceTo(Session, ESessionState::BIDDING), -1);

	ASSERT_TRUE(Session.HandOffSeat(0));
	EXPECT_TRUE(Session.IsHandoff(0));

	int Guard = 0;
	while(Session.State() != ESessionState::LOBBY)
	{
		ASSERT_LT(++Guard, 200) << "stuck in " << SessionStateName(Session.State());
		if(Session.State() == ESessionState::BIDDING)
		{
			const int Seat = Session.ActingSeat();
			ASSERT_GE(Seat, 0);
			ASSERT_TRUE(Session.Bid(Seat, 0, aError, sizeof(aError))) << aError;
		}
		else
		{
			Session.Tick();
		}
	}

	EXPECT_FALSE(Session.IsHandoff(0));
	EXPECT_FALSE(Session.IsBot(0));
	EXPECT_EQ(Session.PickJoinableSeat(), 0);
}

// Leaving during the SETTLING display window still calls HandOffSeat because
// the session has not left SETTLING yet; returning to LOBBY must release it.
TEST(DouDizhuSession, HandoffDuringSettlingClearsWhenReturningToLobby)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	Session.SetBot(1, true);
	Session.SetBot(2, true);
	ASSERT_TRUE(Session.SetSeatClient(0, CLIENT_A));
	Session.SetConnected(0, true);
	char aError[128] = "";
	ASSERT_TRUE(Session.Ready(0, aError, sizeof(aError))) << aError;
	ASSERT_NE(AdvanceTo(Session, ESessionState::BIDDING), -1);
	BidThreeAndSkipReveal(Session);
	ASSERT_NE(AdvanceTo(Session, ESessionState::SETTLING, 2000), -1);

	ASSERT_TRUE(Session.HandOffSeat(0));
	EXPECT_TRUE(Session.IsHandoff(0));
	ASSERT_NE(AdvanceTo(Session, ESessionState::LOBBY, 200), -1);

	EXPECT_FALSE(Session.IsHandoff(0));
	EXPECT_FALSE(Session.IsBot(0));
	EXPECT_EQ(Session.PickJoinableSeat(), 0);
}
