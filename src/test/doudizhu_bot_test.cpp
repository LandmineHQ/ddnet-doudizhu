#include "test.h"

#include <game/server/doudizhu/bot.h>
#include <game/server/doudizhu/bot_nn.h>
#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/rules.h>
#include <game/server/doudizhu/session.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace doudizhu;

namespace
{
const uint64_t s_aSeed[2] = {0x0F1E2D3C4B5A6978ULL, 0x8877665544332211ULL};

bool ResolveBotModelFile(std::string &OutPath)
{
	const char *apPrefixes[] = {"", "../", "../../", "build-release/", "build/"};
	for(const char *pPrefix : apPrefixes)
	{
		std::string Candidate = std::string(pPrefix) + "data/doudizhu_ai.bin";
		std::ifstream File(Candidate, std::ios::binary);
		if(File.good())
		{
			OutPath = Candidate;
			return true;
		}
	}
	return false;
}

struct SScopedBotModel
{
	std::shared_ptr<const CBotNeuralModel> m_Prev;
	explicit SScopedBotModel(bool LoadDefault)
	{
		m_Prev = GetGlobalExpertModel();
		if(!LoadDefault)
		{
			SetGlobalExpertModel(nullptr);
			return;
		}
		std::string Path;
		EXPECT_TRUE(ResolveBotModelFile(Path)) << "missing data/doudizhu_ai.bin";
		if(!Path.empty())
		{
			std::string Err;
			std::shared_ptr<const CBotNeuralModel> pModel = LoadExpertModelFromFile(Path.c_str(), &Err);
			EXPECT_NE(pModel, nullptr) << Err;
			SetGlobalExpertModel(std::move(pModel));
		}
	}
	~SScopedBotModel()
	{
		SetGlobalExpertModel(m_Prev);
	}
};

CConfig FastConfig()
{
	CConfig Config;
	Config.m_DealTicks = 2;
	Config.m_BottomRevealTicks = 2;
	Config.m_BidTicks = 2;
	Config.m_RobTicks = 2;
	Config.m_RevealTicks = 2;
	Config.m_PlayTicks = 2;
	Config.m_SettleTicks = 2;
	return Config;
}

// Builds cards by rank. Repeated ranks take the next suit, and jokers always use
// the joker suit, so a hand can be written as a list of ranks.
CCardList MakeCards(std::initializer_list<int> Ranks)
{
	CCardList Cards;
	int aUsed[RANK_COUNT] = {};
	for(int Rank : Ranks)
	{
		if(Rank >= RANK_BLACK_JOKER)
		{
			Cards.push_back({(uint8_t)Rank, (uint8_t)SUIT_JOKER});
			continue;
		}
		const int Suit = aUsed[Rank]++ % SUIT_COUNT;
		Cards.push_back({(uint8_t)Rank, (uint8_t)Suit});
	}
	SortCards(Cards);
	return Cards;
}

bool SameCards(const CCardList &Left, const CCardList &Right)
{
	if(Left.size() != Right.size())
		return false;
	CCardList A = Left;
	CCardList B = Right;
	SortCards(A);
	SortCards(B);
	for(size_t Index = 0; Index < A.size(); Index++)
	{
		if(A[Index] != B[Index])
			return false;
	}
	return true;
}

bool ActionEquals(const CAction &Left, const CAction &Right)
{
	return Left.m_Seat == Right.m_Seat && Left.m_Type == Right.m_Type &&
		Left.m_Value == Right.m_Value && SameCards(Left.m_Cards, Right.m_Cards);
}

// Fills every seat of a session so a hand can start without clients. SetBot
// marks a seat present and ready, so the table is complete right away and no
// Ready press is needed: Ready() would reject a second press with "not in
// lobby" once the first one started the hand.
void FillBotSeats(CTableSession &Session)
{
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
		Session.SetBot(Seat, true);
	char aError[128] = "";
	ASSERT_TRUE(Session.TryStartFullTable(aError, sizeof(aError))) << aError;
}

int AdvanceTo(CTableSession &Session, ESessionState Target, int MaxTicks = 400)
{
	for(int Used = 0; Used <= MaxTicks; Used++)
	{
		if(Session.State() == Target)
			return Used;
		Session.Tick();
	}
	return -1;
}

// Bids three, declines every rob and skips the reveal, so the hand reaches
// PLAYING with a known landlord.
void ReachPlaying(CTableSession &Session)
{
	FillBotSeats(Session);
	ASSERT_NE(AdvanceTo(Session, ESessionState::BIDDING), -1) << SessionStateName(Session.State());
	const int Bidder = Session.ActingSeat();
	ASSERT_GE(Bidder, 0);
	ASSERT_TRUE(Session.Bid(Bidder, 3));
	while(Session.State() == ESessionState::ROBBING)
	{
		const int Seat = Session.ActingSeat();
		ASSERT_GE(Seat, 0);
		ASSERT_TRUE(Session.DeclineRob(Seat));
	}
	while(Session.State() == ESessionState::BOTTOM_REVEAL)
		Session.Tick();
	if(Session.State() == ESessionState::REVEAL)
	{
		char aError[128] = "";
		ASSERT_TRUE(Session.DeclineReveal(aError, sizeof(aError))) << aError;
	}
	ASSERT_EQ(Session.State(), ESessionState::PLAYING) << SessionStateName(Session.State());
}

// A view built only from public facts. The real session is the source of the
// own hand, the card counts and the action record; no other hand is read, which
// is exactly the contract the search is written against.
CBotObservation ObservationFromSession(const CTableSession &Session, int Seat)
{
	CBotObservation Observation;
	Observation.m_Seat = Seat;
	Observation.m_SeatCount = Session.SeatCount();
	Observation.m_State = Session.State();
	Observation.m_Hand = Session.Seat(Seat).m_Hand;
	for(int Other = 0; Other < Observation.m_SeatCount; Other++)
	{
		Observation.m_aHandCounts[Other] = static_cast<int>(Session.Seat(Other).m_Hand.size());
		Observation.m_aPlayCounts[Other] = Session.Seat(Other).m_PlayCount;
		Observation.m_aDoubled[Other] = Session.Seat(Other).m_Doubled;
		Observation.m_aRevealed[Other] = Session.Seat(Other).m_Revealed;
		if(Session.Seat(Other).m_Revealed)
			Observation.m_aPublicHands[Other] = Session.Seat(Other).m_Hand;
	}
	Observation.m_aHistory = Session.ActionHistory();
	Observation.m_LastPlay = Session.LastPlay();
	Observation.m_LastPlaySeat = Session.LastPlaySeat();
	Observation.m_RoundOpen = Session.IsRoundOpen();
	Observation.m_HighestBid = Session.HighestBid();
	Observation.m_LandlordSeat = Session.LandlordSeat();
	Observation.m_LandlordCandidate = Session.LandlordCandidate();
	Observation.m_BombCount = Session.BombCount();
	Observation.m_BaseScore = Session.Config().m_BaseScore;
	Observation.m_MaxMultiplier = Session.Config().m_MaxMultiplier;
	Observation.m_RobEnabled = Session.Config().m_RobEnabled;
	Observation.m_RevealEnabled = Session.Config().m_RevealEnabled;
	Observation.m_FarmerDoubleEnabled = Session.Config().m_FarmerDoubleEnabled;
	Observation.m_CanReveal = Session.CanLandlordReveal() && Session.LandlordSeat() == Seat;
	Observation.m_CanDouble = Session.CanDouble(Seat);
	Observation.m_BottomPublic = Session.BottomCardsPublic();
	if(Observation.m_BottomPublic)
		Observation.m_BottomCards = Session.BottomCards();
	return Observation;
}

// Cheap settings so a unit test does not spend the acceptance budget.
CBotSearchSettings LiteSettings()
{
	CBotSearchSettings Settings;
	Settings.m_Worlds = 4;
	Settings.m_PlayoutsPerWorld = 1;
	Settings.m_MaxDepth = 12;
	Settings.m_MaxCandidates = 4;
	Settings.m_NodeBudget = 800;
	return Settings;
}

// True when the action is legal for the given position. PASS is legal only while
// following, because the leading seat has to play.
bool IsLegalResponse(const CBotObservation &Observation, const CAction &Action)
{
	if(Action.m_Type == EActionType::PASS)
		return !Observation.m_RoundOpen;
	if(Action.m_Type != EActionType::PLAY)
		return false;
	const CPlay Play = EvaluatePlay(Action.m_Cards);
	if(!Play.IsValid())
		return false;
	// Every card of the action has to come from the hand it claims to play from.
	CCardList Rest = Observation.m_Hand;
	for(const CCard &Card : Action.m_Cards)
	{
		auto It = std::find(Rest.begin(), Rest.end(), Card);
		if(It == Rest.end())
			return false;
		Rest.erase(It);
	}
	if(Observation.m_RoundOpen)
		return true;
	return CanFollow(Play, Observation.m_LastPlay);
}

// Normal approximation interval for the mean of independent observations, given
// their sum and sum of squares. Returns false when there is no variance estimate.
bool MeanCI(double Sum, double SqSum, int Count, double &Mean, double &Low, double &High)
{
	if(Count < 2)
		return false;
	Mean = Sum / static_cast<double>(Count);
	const double Variance = (SqSum - Sum * Sum / static_cast<double>(Count)) / static_cast<double>(Count - 1);
	const double Se = std::sqrt(std::max(0.0, Variance) / static_cast<double>(Count));
	const double Z = 1.959963984540054;
	Low = Mean - Z * Se;
	High = Mean + Z * Se;
	return true;
}
// Exact two sided McNemar test for paired binary outcomes. `OnlyA` and `OnlyB`
// are the discordant pairs; the concordant pairs carry no information about which
// side is better. Returns the sum of both tails of the binomial distribution with
// p = 0.5, capped at 1.
double McNemarExact(int OnlyA, int OnlyB)
{
	const int N = OnlyA + OnlyB;
	if(N == 0)
		return 1.0;
	const int Low = std::min(OnlyA, OnlyB);
	// Sum P(X <= Low) for X ~ Binomial(N, 1/2) exactly in log space, then double it.
	double LogSum = -1e300;
	for(int K = 0; K <= Low; K++)
	{
		// log C(N,K) via cumulative logs keeps N up to a few hundred stable.
		double LogChoose = 0.0;
		for(int I = 0; I < K; I++)
			LogChoose += std::log(static_cast<double>(N - I)) - std::log(static_cast<double>(I + 1));
		const double LogTerm = LogChoose - static_cast<double>(N) * std::log(2.0);
		if(LogSum < -1e299)
			LogSum = LogTerm;
		else
		{
			const double Max = std::max(LogSum, LogTerm);
			LogSum = Max + std::log(std::exp(LogSum - Max) + std::exp(LogTerm - Max));
		}
	}
	return std::min(1.0, 2.0 * std::exp(LogSum));
}
} // namespace

TEST(DouDizhuBot, EstimateRemainingPlaysCountsStructures)
{
	EXPECT_EQ(EstimateRemainingPlays(CCardList()), 0);
	EXPECT_EQ(EstimateRemainingPlays(MakeCards({RANK_BLACK_JOKER, RANK_RED_JOKER})), 1);
	EXPECT_EQ(EstimateRemainingPlays(MakeCards({RANK_THREE, RANK_THREE, RANK_THREE, RANK_THREE})), 1);
	EXPECT_EQ(EstimateRemainingPlays(MakeCards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN})), 1);
	// Two unrelated singles take two plays.
	EXPECT_EQ(EstimateRemainingPlays(MakeCards({RANK_THREE, RANK_SEVEN})), 2);
	// A trio plus a single is one play, and so is a trio plus a pair. Two
	// unrelated singles left over from a trio need two plays.
	EXPECT_EQ(EstimateRemainingPlays(MakeCards({RANK_THREE, RANK_THREE, RANK_THREE})), 1);
	EXPECT_EQ(EstimateRemainingPlays(MakeCards({RANK_THREE, RANK_THREE, RANK_THREE, RANK_SEVEN})), 1);
	EXPECT_EQ(EstimateRemainingPlays(MakeCards({RANK_THREE, RANK_THREE, RANK_THREE, RANK_SEVEN, RANK_SEVEN})), 1);
	EXPECT_EQ(EstimateRemainingPlays(MakeCards({RANK_THREE, RANK_THREE, RANK_THREE, RANK_SEVEN, RANK_NINE})), 2);
	// Two identical ranks over five consecutive values are a pair straight, so
	// they are one play, not two straights.
	const CCardList PairStraight = MakeCards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN,
		RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN});
	EXPECT_EQ(EstimateRemainingPlays(PairStraight), 1);
	// Two disjoint straights stay two plays.
	const CCardList TwoStraights = MakeCards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN,
		RANK_NINE, RANK_TEN, RANK_JACK, RANK_QUEEN, RANK_KING});
	EXPECT_EQ(EstimateRemainingPlays(TwoStraights), 2);
}

TEST(DouDizhuBot, HandStrengthPrefersControlCards)
{
	// Ten scattered cards with no run of five and no pair: each one needs its own
	// play.
	const CCardList Weak = MakeCards({RANK_THREE, RANK_FOUR, RANK_SIX, RANK_SEVEN, RANK_NINE,
		RANK_TEN, RANK_QUEEN, RANK_KING, RANK_ACE, RANK_TWO});
	// An airplane, a pair and a rocket: ten cards in three plays.
	const CCardList Strong = MakeCards({RANK_FIVE, RANK_FIVE, RANK_FIVE, RANK_SIX, RANK_SIX,
		RANK_SIX, RANK_TWO, RANK_TWO, RANK_BLACK_JOKER, RANK_RED_JOKER});
	EXPECT_EQ(EstimateRemainingPlays(Weak), 10);
	EXPECT_EQ(EstimateRemainingPlays(Strong), 3);
	EXPECT_GT(HandStrength(Strong), HandStrength(Weak));
}

TEST(DouDizhuBot, BasicBidsLowWithWeakHand)
{
	SScopedBotModel ModelGuard(true);
	CBotObservation Observation;
	Observation.m_Seat = 0;
	Observation.m_SeatCount = 3;
	Observation.m_State = ESessionState::BIDDING;
	// Seventeen scattered low cards without twos, jokers or bombs.
	Observation.m_Hand = MakeCards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN, RANK_EIGHT,
		RANK_NINE, RANK_TEN, RANK_JACK, RANK_QUEEN, RANK_KING, RANK_ACE, RANK_THREE, RANK_FIVE,
		RANK_SEVEN, RANK_NINE, RANK_JACK});
	Observation.m_HighestBid = 0;

	const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::BASIC, CBotSearchSettings(), 1);
	EXPECT_EQ(Decision.m_Action.m_Type, EActionType::BID);
	EXPECT_LT(Decision.m_Action.m_Value, 3) << "a weak hand must not take the maximum bid";
}

TEST(DouDizhuBot, BasicIsDeterministicForSameSeed)
{
	SScopedBotModel ModelGuard(true);
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ReachPlaying(Session);
	const int Seat = Session.ActingSeat();
	ASSERT_GE(Seat, 0);

	const CBotObservation Observation = ObservationFromSession(Session, Seat);
	const CBotDecision First = ChooseBotAction(Observation, EBotLevel::BASIC, CBotSearchSettings(), 0x1234);
	const CBotDecision Second = ChooseBotAction(Observation, EBotLevel::BASIC, CBotSearchSettings(), 0x1234);
	EXPECT_TRUE(ActionEquals(First.m_Action, Second.m_Action));
}

TEST(DouDizhuBot, ThreeTiersArePureNeuralLegalAndDeterministic)
{
	SScopedBotModel ModelGuard(true);
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ReachPlaying(Session);
	const int Seat = Session.ActingSeat();
	ASSERT_GE(Seat, 0);
	const CBotObservation Observation = ObservationFromSession(Session, Seat);

	const CBotDecision Basic = ChooseBotAction(Observation, EBotLevel::BASIC, CBotSearchSettings(), 0x1234);
	const CBotDecision BasicAgain = ChooseBotAction(Observation, EBotLevel::BASIC, CBotSearchSettings(), 0x1234);
	EXPECT_TRUE(ActionEquals(Basic.m_Action, BasicAgain.m_Action));
	EXPECT_TRUE(IsLegalResponse(Observation, Basic.m_Action));
	EXPECT_FALSE(Basic.m_FellBack);
	EXPECT_FALSE(Basic.m_UsedSearch);

	const CBotDecision Advanced = ChooseBotAction(Observation, EBotLevel::ADVANCED, LiteSettings(), 0xBEEF);
	const CBotDecision AdvancedAgain = ChooseBotAction(Observation, EBotLevel::ADVANCED, LiteSettings(), 0xBEEF);
	EXPECT_TRUE(ActionEquals(Advanced.m_Action, AdvancedAgain.m_Action));
	EXPECT_TRUE(IsLegalResponse(Observation, Advanced.m_Action));
	EXPECT_FALSE(Advanced.m_FellBack);
	EXPECT_TRUE(Advanced.m_UsedSearch);

	const CBotDecision Expert = ChooseBotAction(Observation, EBotLevel::EXPERT, LiteSettings(), 0xC0FFEE);
	const CBotDecision ExpertAgain = ChooseBotAction(Observation, EBotLevel::EXPERT, LiteSettings(), 0xC0FFEE);
	EXPECT_TRUE(ActionEquals(Expert.m_Action, ExpertAgain.m_Action));
	EXPECT_TRUE(IsLegalResponse(Observation, Expert.m_Action));
	EXPECT_FALSE(Expert.m_FellBack);
	EXPECT_TRUE(Expert.m_UsedSearch);
	EXPECT_LE(Expert.m_Nodes, LiteSettings().m_NodeBudget);
}

TEST(DouDizhuBot, NoModelFallsBackSafelyWithoutHeuristics)
{
	SScopedBotModel EmptyGuard(false);
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ReachPlaying(Session);
	const int Seat = Session.ActingSeat();
	ASSERT_GE(Seat, 0);
	const CBotObservation Observation = ObservationFromSession(Session, Seat);

	for(EBotLevel Level : {EBotLevel::BASIC, EBotLevel::ADVANCED, EBotLevel::EXPERT})
	{
		const CBotDecision Decision = ChooseBotAction(Observation, Level, LiteSettings(), 0x42);
		EXPECT_TRUE(Decision.m_FellBack);
		EXPECT_EQ(Decision.m_FallbackReason, EBotFallbackReason::NO_MODEL);
		EXPECT_TRUE(IsLegalResponse(Observation, Decision.m_Action));
		EXPECT_FALSE(BotWantsToDouble(Observation, Level));
	}
}

TEST(DouDizhuBot, BasicPlaysOutWhenItCanWinNow)
{
	SScopedBotModel ModelGuard(true);
	CBotObservation Observation;
	Observation.m_Seat = 0;
	Observation.m_SeatCount = 3;
	Observation.m_State = ESessionState::PLAYING;
	Observation.m_LandlordSeat = 0;
	Observation.m_Hand = MakeCards({RANK_SEVEN, RANK_SEVEN});
	Observation.m_aHandCounts[0] = 2;
	Observation.m_aHandCounts[1] = 10;
	Observation.m_aHandCounts[2] = 10;
	Observation.m_RoundOpen = true;
	// Record the 32 already-played cards so the public 54-card deck is consistent.
	CCardList Remaining = StandardDeck();
	for(const CCard &Card : Observation.m_Hand)
	{
		auto It = std::find(Remaining.begin(), Remaining.end(), Card);
		if(It != Remaining.end())
			Remaining.erase(It);
	}
	for(int i = 0; i < 32 && i < static_cast<int>(Remaining.size()); i++)
	{
		CActionRecord Rec;
		Rec.m_Seat = 1;
		Rec.m_Type = EActionType::PLAY;
		Rec.m_Cards = {Remaining[static_cast<size_t>(i)]};
		Observation.m_aHistory.push_back(Rec);
	}

	const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::BASIC, CBotSearchSettings(), 7);
	EXPECT_FALSE(Decision.m_FellBack);
	ASSERT_EQ(Decision.m_Action.m_Type, EActionType::PLAY);
	EXPECT_EQ(Decision.m_Action.m_Cards.size(), 2u) << "the whole hand is one pair and must be played";
}

TEST(DouDizhuBot, BasicLetsWinningTeammateKeepTheLead)
{
	SScopedBotModel ModelGuard(true);
	// Seat 1 and seat 2 are farmers, seat 0 is the landlord. Seat 1 leads a high
	// card with one card left; seat 2 must not overtake a winning teammate.
	CBotObservation Observation;
	Observation.m_Seat = 2;
	Observation.m_SeatCount = 3;
	Observation.m_State = ESessionState::PLAYING;
	Observation.m_LandlordSeat = 0;
	Observation.m_Hand = MakeCards({RANK_BLACK_JOKER, RANK_FOUR, RANK_SIX});
	Observation.m_aHandCounts[0] = 2;
	Observation.m_aHandCounts[1] = 1;
	Observation.m_aHandCounts[2] = 3;
	Observation.m_aRevealed[0] = true;
	Observation.m_aPublicHands[0] = MakeCards({RANK_FIVE, RANK_NINE});
	Observation.m_aRevealed[1] = true;
	Observation.m_aPublicHands[1] = MakeCards({RANK_THREE});
	Observation.m_LastPlay = EvaluatePlay(MakeCards({RANK_TWO}));
	ASSERT_TRUE(Observation.m_LastPlay.IsValid());
	Observation.m_LastPlaySeat = 1;
	Observation.m_RoundOpen = false;
	// Populate history with remaining deck cards for valid 54-card conservation.
	CCardList Remaining = StandardDeck();
	auto RemoveCards = [&Remaining](const CCardList &List) {
		for(const CCard &Card : List)
		{
			auto It = std::find(Remaining.begin(), Remaining.end(), Card);
			if(It != Remaining.end())
				Remaining.erase(It);
		}
	};
	RemoveCards(Observation.m_Hand);
	RemoveCards(Observation.m_aPublicHands[0]);
	RemoveCards(Observation.m_aPublicHands[1]);
	for(const CCard &Card : Remaining)
	{
		CActionRecord Rec;
		Rec.m_Seat = 0;
		Rec.m_Type = EActionType::PLAY;
		Rec.m_Cards = {Card};
		Observation.m_aHistory.push_back(Rec);
	}

	const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::ADVANCED, LiteSettings(), 3);
	EXPECT_EQ(Decision.m_Action.m_Type, EActionType::PASS) << "a winning teammate keeps the lead";
}

TEST(DouDizhuBot, AdvancedSearchesMultipleWorldsAndReturnsALegalAction)
{
	SScopedBotModel ModelGuard(true);
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ReachPlaying(Session);
	const int Seat = Session.ActingSeat();
	ASSERT_GE(Seat, 0);

	const CBotObservation Observation = ObservationFromSession(Session, Seat);
	const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::ADVANCED, LiteSettings(), 0xBEEF);

	ASSERT_TRUE(Decision.m_UsedSearch) << "fallback=" << Decision.m_FellBack;
	EXPECT_FALSE(Decision.m_FellBack);
	EXPECT_GE(Decision.m_Worlds, 1);
	EXPECT_GT(Decision.m_Simulations, 0);
	EXPECT_GT(Decision.m_Nodes, 0);
	EXPECT_LE(Decision.m_Nodes, LiteSettings().m_NodeBudget);
	EXPECT_TRUE(IsLegalResponse(Observation, Decision.m_Action))
		<< "the neural engine returned an action the rules reject";

	const CBotDecision Again = ChooseBotAction(Observation, EBotLevel::ADVANCED, LiteSettings(), 0xBEEF);
	EXPECT_TRUE(ActionEquals(Decision.m_Action, Again.m_Action)) << "the same seed must repeat the decision";
}

TEST(DouDizhuBot, AdvancedRespectsNodeBudget)
{
	SScopedBotModel ModelGuard(true);
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ReachPlaying(Session);
	const int Seat = Session.ActingSeat();
	ASSERT_GE(Seat, 0);

	CBotSearchSettings Settings = LiteSettings();
	Settings.m_NodeBudget = 100;
	const CBotObservation Observation = ObservationFromSession(Session, Seat);
	const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::ADVANCED, Settings, 99);
	EXPECT_LE(Decision.m_Nodes, 100);
	EXPECT_TRUE(IsLegalResponse(Observation, Decision.m_Action));
}

TEST(DouDizhuBot, AdvancedFallsBackOnInconsistentPublicCounts)
{
	SScopedBotModel ModelGuard(true);
	// The unseen card pool cannot match two opponents holding twenty cards each
	// alongside a ten card hand, so no world can be built and the search must say
	// so instead of silently inventing cards.
	CBotObservation Observation;
	Observation.m_Seat = 0;
	Observation.m_SeatCount = 3;
	Observation.m_State = ESessionState::PLAYING;
	Observation.m_LandlordSeat = 0;
	Observation.m_Hand = MakeCards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN, RANK_EIGHT,
		RANK_NINE, RANK_TEN, RANK_JACK, RANK_QUEEN});
	Observation.m_aHandCounts[0] = 10;
	Observation.m_aHandCounts[1] = 20;
	Observation.m_aHandCounts[2] = 20;
	Observation.m_RoundOpen = true;

	const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::ADVANCED, LiteSettings(), 5);
	EXPECT_TRUE(Decision.m_FellBack);
	EXPECT_FALSE(Decision.m_UsedSearch);
	EXPECT_EQ(Decision.m_Worlds, 0);
}

TEST(DouDizhuBot, ExpertSearchesAndReturnsLegalDeterministicAction)
{
	SScopedBotModel ModelGuard(true);
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ReachPlaying(Session);
	const int Seat = Session.ActingSeat();
	ASSERT_GE(Seat, 0);

	const CBotObservation Observation = ObservationFromSession(Session, Seat);
	const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::EXPERT, LiteSettings(), 0xC0FFEE);
	ASSERT_TRUE(Decision.m_UsedSearch) << "fallback=" << Decision.m_FellBack;
	EXPECT_FALSE(Decision.m_FellBack);
	EXPECT_GE(Decision.m_Worlds, 1);
	EXPECT_GT(Decision.m_Simulations, 0);
	EXPECT_GT(Decision.m_Nodes, 0);
	EXPECT_LE(Decision.m_Nodes, LiteSettings().m_NodeBudget);
	EXPECT_TRUE(IsLegalResponse(Observation, Decision.m_Action));

	const CBotDecision Again = ChooseBotAction(Observation, EBotLevel::EXPERT, LiteSettings(), 0xC0FFEE);
	EXPECT_TRUE(ActionEquals(Decision.m_Action, Again.m_Action));
}

TEST(DouDizhuBot, ExpertRespectsNodeBudget)
{
	SScopedBotModel ModelGuard(true);
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ReachPlaying(Session);
	const int Seat = Session.ActingSeat();
	ASSERT_GE(Seat, 0);

	CBotSearchSettings Settings = LiteSettings();
	Settings.m_NodeBudget = 100;
	const CBotObservation Observation = ObservationFromSession(Session, Seat);
	const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::EXPERT, Settings, 77);
	EXPECT_LE(Decision.m_Nodes, 100);
	EXPECT_TRUE(IsLegalResponse(Observation, Decision.m_Action));
}

TEST(DouDizhuBot, ExpertFallsBackOnInconsistentPublicCounts)
{
	SScopedBotModel ModelGuard(true);
	CBotObservation Observation;
	Observation.m_Seat = 0;
	Observation.m_SeatCount = 3;
	Observation.m_State = ESessionState::PLAYING;
	Observation.m_LandlordSeat = 0;
	Observation.m_Hand = MakeCards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN, RANK_EIGHT,
		RANK_NINE, RANK_TEN, RANK_JACK, RANK_QUEEN});
	Observation.m_aHandCounts[0] = 10;
	Observation.m_aHandCounts[1] = 20;
	Observation.m_aHandCounts[2] = 20;
	Observation.m_RoundOpen = true;

	const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::EXPERT, LiteSettings(), 5);
	EXPECT_TRUE(Decision.m_FellBack);
	EXPECT_FALSE(Decision.m_UsedSearch);
	EXPECT_EQ(Decision.m_Worlds, 0);
}

TEST(DouDizhuBot, SessionActionHistoryRecordsFactsAndClearsOnNewHand)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	FillBotSeats(Session);
	ASSERT_NE(AdvanceTo(Session, ESessionState::BIDDING), -1) << SessionStateName(Session.State());

	int Bids = 0;
	while(Session.State() == ESessionState::BIDDING)
	{
		const int Seat = Session.ActingSeat();
		ASSERT_GE(Seat, 0);
		ASSERT_TRUE(Session.Bid(Seat, Bids == 0 ? 3 : 0));
		Bids++;
	}
	while(Session.State() == ESessionState::ROBBING)
	{
		const int Seat = Session.ActingSeat();
		ASSERT_GE(Seat, 0);
		ASSERT_TRUE(Session.DeclineRob(Seat));
	}
	while(Session.State() == ESessionState::BOTTOM_REVEAL)
		Session.Tick();
	if(Session.State() == ESessionState::REVEAL)
	{
		char aError[128] = "";
		ASSERT_TRUE(Session.DeclineReveal(aError, sizeof(aError))) << aError;
	}
	ASSERT_EQ(Session.State(), ESessionState::PLAYING) << SessionStateName(Session.State());

	const std::vector<CActionRecord> &History = Session.ActionHistory();
	ASSERT_FALSE(History.empty());
	int Bids0 = 0;
	for(const CActionRecord &Record : History)
	{
		if(Record.m_Type == EActionType::BID)
			Bids0++;
		EXPECT_GE(Record.m_Seat, 0);
	}
	EXPECT_EQ(Bids0, Bids) << "every accepted bid is in the public record";

	// A play appends its cards, and a pass appends a seat with no cards.
	const int Leader = Session.ActingSeat();
	ASSERT_GE(Leader, 0);
	const size_t Before = Session.ActionHistory().size();
	CCardList First;
	First.push_back(Session.Seat(Leader).m_Hand.front());
	char aError[128] = "";
	ASSERT_TRUE(Session.Play(Leader, First, aError, sizeof(aError))) << aError;
	const std::vector<CActionRecord> &AfterPlay = Session.ActionHistory();
	ASSERT_EQ(AfterPlay.size(), Before + 1);
	EXPECT_EQ(AfterPlay.back().m_Type, EActionType::PLAY);
	EXPECT_TRUE(SameCards(AfterPlay.back().m_Cards, First));

	// Every other seat passes, which fills the record with passes.
	for(int Turn = 0; Turn < Session.SeatCount() - 1; Turn++)
	{
		const int Seat = Session.ActingSeat();
		ASSERT_GE(Seat, 0);
		ASSERT_TRUE(Session.Pass(Seat));
	}
	const std::vector<CActionRecord> &AfterPasses = Session.ActionHistory();
	int Passes = 0;
	for(const CActionRecord &Record : AfterPasses)
	{
		if(Record.m_Type == EActionType::PASS)
			Passes++;
	}
	EXPECT_EQ(Passes, Session.SeatCount() - 1);

	Session.ResetToLobby();
	EXPECT_TRUE(Session.ActionHistory().empty()) << "a new hand must not inherit the old record";
}

// Measures one decision per level on a real mid hand position. Disabled by
// default because the number is only meaningful when the process is otherwise
// idle; run it with --gtest_also_run_disabled_tests.
TEST(DouDizhuBot, DISABLED_AdvancedDecisionBenchmark)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ReachPlaying(Session);
	const int Seat = Session.ActingSeat();
	ASSERT_GE(Seat, 0);
	const CBotObservation Observation = ObservationFromSession(Session, Seat);

	CBotSearchSettings Settings;
	const char *pWorlds = std::getenv("DDZ_BENCHMARK_WORLDS");
	if(pWorlds != nullptr)
		Settings.m_Worlds = std::max(1, std::atoi(pWorlds));
	const char *pNodes = std::getenv("DDZ_BENCHMARK_NODES");
	if(pNodes != nullptr)
		Settings.m_NodeBudget = std::max(100, std::atoi(pNodes));

	double BasicMs = 0.0;
	{
		const auto Start = std::chrono::steady_clock::now();
		ChooseBotAction(Observation, EBotLevel::BASIC, Settings, 1);
		const auto End = std::chrono::steady_clock::now();
		BasicMs = std::chrono::duration<double, std::milli>(End - Start).count();
	}

	double TotalMs = 0.0;
	double MinMs = 1e9;
	double MaxMs = 0.0;
	int Simulations = 0;
	int Nodes = 0;
	int Depth = 0;
	const int Runs = 10;
	for(int Run = 0; Run < Runs; Run++)
	{
		const auto Start = std::chrono::steady_clock::now();
		const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::ADVANCED, Settings,
			static_cast<uint64_t>(Run) * 0x9E3779B97F4A7C15ULL + 1);
		const auto End = std::chrono::steady_clock::now();
		const double Ms = std::chrono::duration<double, std::milli>(End - Start).count();
		TotalMs += Ms;
		MinMs = std::min(MinMs, Ms);
		MaxMs = std::max(MaxMs, Ms);
		Simulations += Decision.m_Simulations;
		Nodes += Decision.m_Nodes;
		Depth = std::max(Depth, Decision.m_MaxDepthReached);
	}

	printf("[bot-benchmark] worlds=%d playouts=%d depth=%d candidates=%d budget=%d\n",
		Settings.m_Worlds, Settings.m_PlayoutsPerWorld, Settings.m_MaxDepth, Settings.m_MaxCandidates,
		Settings.m_NodeBudget);
	printf("[bot-benchmark] basic_ms=%.3f advanced_mean_ms=%.3f min_ms=%.3f max_ms=%.3f runs=%d nodes_mean=%.1f sims_mean=%.1f depth_max=%d\n",
		BasicMs, TotalMs / Runs, MinMs, MaxMs, Runs, static_cast<double>(Nodes) / Runs,
		static_cast<double>(Simulations) / Runs, Depth);
	EXPECT_GT(TotalMs, 0.0);
}

namespace
{
// One finished hand of the self play benchmark. `m_Complete` is what makes a hand
// usable: an initialization failure, a rejected action or an exhausted guard
// must never be counted as a win or a loss.
struct SSelfPlayOutcome
{
	bool m_Complete = false;
	bool m_InitializeFailed = false;
	bool m_GuardExhausted = false;
	bool m_InvalidSettle = false;
	int m_FailedActions = 0;
	int m_LandlordSeat = -1;
	bool m_LandlordWon = false;
	int m_aDelta[MAX_SEATS] = {};
	int m_aDoubles[MAX_SEATS] = {};
	double m_AdvancedMs = 0.0;
};

// Plays one whole hand with the levels fixed per seat, the way the controller
// fixes them when a seat becomes a bot: one decision from the public observation,
// applied through the validated session wrapper. Doubling is included because the
// product path performs it before a farmer's first play and the two levels answer
// it with different thresholds.
bool SelfPlayDeal(const uint64_t aSeed[2], const bool *pAdvanced, const CBotSearchSettings &Settings,
	SSelfPlayOutcome &Outcome)
{
	CTableSession Session;
	if(!Session.Init(FastConfig(), aSeed))
	{
		Outcome.m_InitializeFailed = true;
		return false;
	}
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
		Session.SetBot(Seat, true);
	char aStartError[128] = "";
	if(!Session.TryStartFullTable(aStartError, sizeof(aStartError)))
	{
		Outcome.m_InitializeFailed = true;
		printf("[bot-selfplay] table did not start: %s\n", aStartError);
		return false;
	}

	const int GuardLimit = 40000;
	int Guard = 0;
	while(Session.State() != ESessionState::LOBBY && Guard < GuardLimit)
	{
		Guard++;
		const ESessionState State = Session.State();
		if(State == ESessionState::DEALING || State == ESessionState::SETTLING)
		{
			Session.Tick();
			continue;
		}
		const int Seat = Session.ActingSeat();
		if(Seat < 0)
		{
			Session.Tick();
			continue;
		}
		const EBotLevel Level = pAdvanced[Seat] ? EBotLevel::ADVANCED : EBotLevel::BASIC;
		const CBotObservation Observation = ObservationFromSession(Session, Seat);
		// The seed mixes only integer facts of the position, so both deployments of
		// a deal hand the same seat the same stream at the same point of the hand.
		const uint64_t Seed = (static_cast<uint64_t>(Session.HandIndex()) + 1) * 0x9E3779B97F4A7C15ULL ^
			(static_cast<uint64_t>(Seat) + 1) * 0xBF58476D1CE4E5B9ULL ^
			(static_cast<uint64_t>(Session.TickCount()) + 1) * 0x94D049BB133111EBULL ^
			static_cast<uint64_t>(static_cast<int>(State)) * 0xD6E8FEB86659FD93ULL;
		const auto Start = std::chrono::steady_clock::now();
		const CBotDecision Decision = ChooseBotAction(Observation, Level, Settings, Seed);
		if(Level == EBotLevel::ADVANCED)
			Outcome.m_AdvancedMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - Start).count();

		if(State == ESessionState::PLAYING && BotWantsToDouble(Observation, Level) && Session.Double(Seat))
			Outcome.m_aDoubles[Seat]++;

		char aError[128] = "";
		bool Applied = false;
		switch(State)
		{
		case ESessionState::BIDDING:
			Applied = Session.Bid(Seat, Decision.m_Action.m_Value, aError, sizeof(aError));
			break;
		case ESessionState::ROBBING:
			Applied = Decision.m_Action.m_Type == EActionType::ROB ? Session.Rob(Seat, aError, sizeof(aError)) :
																			Session.DeclineRob(Seat, aError, sizeof(aError));
			break;
		case ESessionState::REVEAL:
			Applied = Decision.m_Action.m_Type == EActionType::REVEAL ? Session.Reveal(Seat, aError, sizeof(aError)) :
																				Session.DeclineReveal(aError, sizeof(aError));
			break;
		case ESessionState::PLAYING:
			if(Decision.m_Action.m_Type == EActionType::PLAY)
				Applied = Session.Play(Seat, Decision.m_Action.m_Cards, aError, sizeof(aError));
			else
				Applied = Session.Pass(Seat, aError, sizeof(aError));
			break;
		default:
			break;
		}
		if(!Applied)
		{
			// A rejected action is a defect, not a result: it is counted and
			// printed, and the campaign has to fail at the end.
			Outcome.m_FailedActions++;
			printf("[bot-selfplay] rejected; seat=%d state=%s error=%s\n", Seat, SessionStateName(State), aError);
			Session.Tick();
		}
	}
	if(Session.State() != ESessionState::LOBBY)
	{
		Outcome.m_GuardExhausted = true;
		return false;
	}
	const CSettleResult &Settle = Session.SettleResult();
	if(!Settle.m_Valid)
	{
		Outcome.m_InvalidSettle = true;
		return false;
	}
	Outcome.m_Complete = true;
	Outcome.m_LandlordSeat = Settle.m_LandlordSeat;
	Outcome.m_LandlordWon = Settle.m_LandlordWon;
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
		Outcome.m_aDelta[Seat] = Settle.m_aDelta[Seat];
	return true;
}

// 95% Wilson score interval for a binomial proportion. Unlike the normal
// approximation it stays inside [0,1] and still behaves at a few hundred samples.
void Wilson95(int Wins, int Total, double &Low, double &High)
{
	if(Total <= 0)
	{
		Low = 0.0;
		High = 1.0;
		return;
	}
	const double Z = 1.959963984540054;
	const double N = static_cast<double>(Total);
	const double P = static_cast<double>(Wins) / N;
	const double Denom = 1.0 + Z * Z / N;
	const double Center = (P + Z * Z / (2.0 * N)) / Denom;
	const double Half = Z * std::sqrt(P * (1.0 - P) / N + Z * Z / (4.0 * N * N)) / Denom;
	Low = std::max(0.0, Center - Half);
	High = std::min(1.0, Center + Half);
}
} // namespace

// Plays every deal three times, which isolates one seat's level from its
// opponents'.
//
//   A: the rotating seat advanced, the other two basic.
//   B: the rotating seat basic, the other two advanced.
//   C: every seat basic, the common baseline.
//
// Bidding, robbing and the reveal use the same heuristic at both levels, so all
// three deployments of a deal reach the same landlord on the same cards; a
// mismatch invalidates the deal instead of being averaged away.
//
// A and C differ in exactly one decision maker: the rotating seat. Their paired
// difference is therefore the effect of that seat's level on that seat's result,
// with identical cards, identical landlord and identical opponents. This is the
// primary measurement and its interval is computed over deals, which are
// independent samples. B and C differ in two seats at once and are reported as a
// secondary "two advanced against one basic" deployment, not as a per seat effect.
//
// The score difference is not a pure play strength measure: the advanced level
// applies a stricter doubling threshold, so part of any difference comes from
// stake decisions rather than card play. Doubling counts are printed beside it.
//
// Disabled by default. `DDZ_BENCHMARK_HANDS` is the number of deals (default 100),
// so a run plays 3 * deals hands.
TEST(DouDizhuBot, DISABLED_AdvancedVsBasicSelfPlayBenchmark)
{
	int Deals = 100;
	const char *pDeals = std::getenv("DDZ_BENCHMARK_HANDS");
	if(pDeals != nullptr)
		Deals = std::max(1, std::atoi(pDeals));

	CBotSearchSettings Settings;
	const char *pWorlds = std::getenv("DDZ_BENCHMARK_WORLDS");
	if(pWorlds != nullptr)
		Settings.m_Worlds = std::max(1, std::atoi(pWorlds));
	const char *pNodes = std::getenv("DDZ_BENCHMARK_NODES");
	if(pNodes != nullptr)
		Settings.m_NodeBudget = std::max(100, std::atoi(pNodes));

	// A second campaign on an independent card stream makes the result a
	// replication instead of a single sample. `DDZ_BENCHMARK_SEED` selects it;
	// leaving it unset keeps the default stream the earlier runs used.
	uint64_t aMaster[2] = {s_aSeed[0], s_aSeed[1]};
	const char *pSeed = std::getenv("DDZ_BENCHMARK_SEED");
	if(pSeed != nullptr)
	{
		const long long Offset = std::atoll(pSeed);
		aMaster[0] += static_cast<uint64_t>(Offset) * 0xD6E8FEB86659FD93ULL;
		aMaster[1] ^= static_cast<uint64_t>(Offset + 1) * 0x94D049BB133111EBULL;
	}

	const int SeatCount = FastConfig().m_SeatCount;
	int CompletedDeployments = 0;
	int FailedActions = 0;
	int InitializeFailed = 0;
	int GuardExhausted = 0;
	int InvalidSettle = 0;
	int LandlordMismatch = 0;
	int UsableDeals = 0;

	// Primary: rotating seat, deployment A (advanced) minus C (basic).
	double RotatingDeltaSum = 0.0;
	double RotatingDeltaSqSum = 0.0;
	int RotatingAdvancedWins = 0;
	int RotatingBasicWins = 0;
	int AdvancedOnlyWins = 0;
	int BasicOnlyWins = 0;
	int AgreementWins = 0;
	int AgreementLosses = 0;
	int RotatingAdvancedLandlordHands = 0;
	int RotatingAdvancedLandlordWins = 0;
	int RotatingBasicLandlordWins = 0;
	long long RotatingAdvancedDeltaSum = 0;
	long long RotatingBasicDeltaSum = 0;

	// Secondary: the two advanced seats of deployment B against the same two seats
	// in the all basic baseline.
	double TwoUpDeltaSum = 0.0;
	double TwoUpDeltaSqSum = 0.0;
	int TwoUpHands = 0;

	int AdvancedDoubles = 0;
	int BasicDoubles = 0;
	int AdvancedSeatHands = 0;
	int BasicSeatHands = 0;
	double AdvancedMs = 0.0;

	// Deployment A camp view, kept because it is the shape a player sees: exactly
	// one advanced seat, so its camp result is well defined.
	int CampHands = 0;
	int CampWins = 0;

	const auto CampaignStart = std::chrono::steady_clock::now();

	for(int Deal = 0; Deal < Deals; Deal++)
	{
		uint64_t aSeed[2] = {aMaster[0] + static_cast<uint64_t>(Deal) * 0x9E3779B97F4A7C15ULL,
			aMaster[1] ^ (static_cast<uint64_t>(Deal) + 1) * 0xD6E8FEB86659FD93ULL};
		const int RotatingSeat = Deal % SeatCount;

		bool aAdvanced[3][MAX_SEATS] = {};
		SSelfPlayOutcome aOutcome[3];
		bool aAllComplete = true;
		for(int Deploy = 0; Deploy < 3; Deploy++)
		{
			for(int Seat = 0; Seat < SeatCount; Seat++)
			{
				if(Deploy == 0)
					aAdvanced[Deploy][Seat] = Seat == RotatingSeat;
				else if(Deploy == 1)
					aAdvanced[Deploy][Seat] = Seat != RotatingSeat;
				else
					aAdvanced[Deploy][Seat] = false;
			}

			SSelfPlayOutcome &Run = aOutcome[Deploy];
			SelfPlayDeal(aSeed, aAdvanced[Deploy], Settings, Run);
			FailedActions += Run.m_FailedActions;
			InitializeFailed += Run.m_InitializeFailed ? 1 : 0;
			GuardExhausted += Run.m_GuardExhausted ? 1 : 0;
			InvalidSettle += Run.m_InvalidSettle ? 1 : 0;
			AdvancedMs += Run.m_AdvancedMs;
			if(!Run.m_Complete)
			{
				aAllComplete = false;
				printf("[bot-selfplay] incomplete deal=%d deploy=%d failed_actions=%d init_failed=%d guard=%d invalid_settle=%d\n",
					Deal, Deploy, Run.m_FailedActions, Run.m_InitializeFailed ? 1 : 0,
					Run.m_GuardExhausted ? 1 : 0, Run.m_InvalidSettle ? 1 : 0);
				continue;
			}
			CompletedDeployments++;
			for(int Seat = 0; Seat < SeatCount; Seat++)
			{
				if(aAdvanced[Deploy][Seat])
				{
					AdvancedDoubles += Run.m_aDoubles[Seat];
					AdvancedSeatHands++;
				}
				else
				{
					BasicDoubles += Run.m_aDoubles[Seat];
					BasicSeatHands++;
				}
			}
		}
		if(!aAllComplete)
			continue;
		if(aOutcome[0].m_LandlordSeat != aOutcome[1].m_LandlordSeat ||
			aOutcome[0].m_LandlordSeat != aOutcome[2].m_LandlordSeat)
		{
			LandlordMismatch++;
			printf("[bot-selfplay] landlord mismatch deal=%d a=%d b=%d c=%d\n", Deal,
				aOutcome[0].m_LandlordSeat, aOutcome[1].m_LandlordSeat, aOutcome[2].m_LandlordSeat);
			continue;
		}
		UsableDeals++;

		const int Landlord = aOutcome[0].m_LandlordSeat;
		const bool RotatingIsLandlord = RotatingSeat == Landlord;
		const bool AdvancedWon = RotatingIsLandlord ? aOutcome[0].m_LandlordWon : !aOutcome[0].m_LandlordWon;
		const bool BasicWon = RotatingIsLandlord ? aOutcome[2].m_LandlordWon : !aOutcome[2].m_LandlordWon;
		const double Delta = static_cast<double>(aOutcome[0].m_aDelta[RotatingSeat] - aOutcome[2].m_aDelta[RotatingSeat]);
		RotatingDeltaSum += Delta;
		RotatingDeltaSqSum += Delta * Delta;
		RotatingAdvancedDeltaSum += aOutcome[0].m_aDelta[RotatingSeat];
		RotatingBasicDeltaSum += aOutcome[2].m_aDelta[RotatingSeat];
		RotatingAdvancedWins += AdvancedWon ? 1 : 0;
		RotatingBasicWins += BasicWon ? 1 : 0;
		if(AdvancedWon && !BasicWon)
			AdvancedOnlyWins++;
		else if(!AdvancedWon && BasicWon)
			BasicOnlyWins++;
		else if(AdvancedWon)
			AgreementWins++;
		else
			AgreementLosses++;
		if(RotatingIsLandlord)
		{
			RotatingAdvancedLandlordHands++;
			RotatingAdvancedLandlordWins += AdvancedWon ? 1 : 0;
			RotatingBasicLandlordWins += BasicWon ? 1 : 0;
		}

		// Deployment B against the all basic baseline, same two seats on both sides.
		double TwoUpDelta = 0.0;
		for(int Seat = 0; Seat < SeatCount; Seat++)
		{
			if(!aAdvanced[1][Seat])
				continue;
			TwoUpDelta += static_cast<double>(aOutcome[1].m_aDelta[Seat] - aOutcome[2].m_aDelta[Seat]);
		}
		TwoUpDeltaSum += TwoUpDelta;
		TwoUpDeltaSqSum += TwoUpDelta * TwoUpDelta;
		TwoUpHands++;

		CampHands++;
		CampWins += AdvancedWon ? 1 : 0;
	}
	const double CampaignMs = std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - CampaignStart)
								  .count();

	const int TotalHands = Deals * 3;
	printf("[bot-selfplay] deals=%d total_hands=%d usable_deals=%d completed_hands=%d failed_actions=%d init_failed=%d guard_exhausted=%d invalid_settle=%d landlord_mismatch=%d\n",
		Deals, TotalHands, UsableDeals, CompletedDeployments, FailedActions, InitializeFailed,
		GuardExhausted, InvalidSettle, LandlordMismatch);

	double DeltaMean = 0.0;
	double DeltaLow = 0.0;
	double DeltaHigh = 0.0;
	const bool DeltaHasCi = MeanCI(RotatingDeltaSum, RotatingDeltaSqSum, UsableDeals, DeltaMean, DeltaLow, DeltaHigh);
	printf("[bot-selfplay] paired_single_seat deals=%d advanced_delta_total=%lld basic_delta_total=%lld mean_delta=%.3f ci95=[%.3f,%.3f]\n",
		UsableDeals, RotatingAdvancedDeltaSum, RotatingBasicDeltaSum, DeltaMean,
		DeltaHasCi ? DeltaLow : -1e9, DeltaHasCi ? DeltaHigh : 1e9);
	printf("[bot-selfplay] paired_single_seat wins advanced=%d basic=%d advanced_only=%d basic_only=%d both_won=%d both_lost=%d mcnemar_p=%.4f\n",
		RotatingAdvancedWins, RotatingBasicWins, AdvancedOnlyWins, BasicOnlyWins, AgreementWins, AgreementLosses,
		McNemarExact(AdvancedOnlyWins, BasicOnlyWins));
	if(RotatingAdvancedLandlordHands > 0)
		printf("[bot-selfplay] paired_single_seat rotating_landlord_hands=%d advanced_wins=%d basic_wins=%d\n",
			RotatingAdvancedLandlordHands, RotatingAdvancedLandlordWins, RotatingBasicLandlordWins);

	double TwoUpMean = 0.0;
	double TwoUpLow = 0.0;
	double TwoUpHigh = 0.0;
	const bool TwoUpHasCi = MeanCI(TwoUpDeltaSum, TwoUpDeltaSqSum, TwoUpHands, TwoUpMean, TwoUpLow, TwoUpHigh);
	printf("[bot-selfplay] paired_two_advanced_seats deals=%d mean_delta=%.3f ci95=[%.3f,%.3f]\n",
		TwoUpHands, TwoUpMean, TwoUpHasCi ? TwoUpLow : -1e9, TwoUpHasCi ? TwoUpHigh : 1e9);

	double CampLow = 0.0;
	double CampHigh = 0.0;
	Wilson95(CampWins, CampHands, CampLow, CampHigh);
	printf("[bot-selfplay] deploy_a_camp hands=%d wins=%d rate=%.4f ci95=[%.4f,%.4f]\n",
		CampHands, CampWins, CampHands > 0 ? static_cast<double>(CampWins) / CampHands : 0.0, CampLow, CampHigh);
	printf("[bot-selfplay] doubles_per_seat advanced=%d/%d basic=%d/%d advanced_ms_total=%.1f wall_ms=%.1f settings worlds=%d playouts=%d depth=%d nodes=%d\n",
		AdvancedDoubles, AdvancedSeatHands, BasicDoubles, BasicSeatHands, AdvancedMs, CampaignMs,
		Settings.m_Worlds, Settings.m_PlayoutsPerWorld, Settings.m_MaxDepth, Settings.m_NodeBudget);

	// A benchmark whose hands did not all finish is not a strength measurement, so
	// the test fails instead of reporting a rate over whatever happened to settle.
	EXPECT_EQ(FailedActions, 0) << "a rejected action invalidates the sample";
	EXPECT_EQ(LandlordMismatch, 0) << "the three deployments of a deal must face the same hand";
	EXPECT_EQ(CompletedDeployments, TotalHands) << "every requested hand has to settle";
	EXPECT_EQ(UsableDeals, Deals) << "every deal needs all three deployments";
	EXPECT_TRUE(DeltaHasCi) << "a mean interval needs at least two deals";
}
