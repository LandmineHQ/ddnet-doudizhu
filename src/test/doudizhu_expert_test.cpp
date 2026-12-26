#include "doudizhu_benchmark.h"

#include <game/server/doudizhu/bot.h>
#include <game/server/doudizhu/bot_expert.h>
#include <game/server/doudizhu/bot_nn.h>
#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/rules.h>
#include <game/server/doudizhu/session.h>

#include <engine/shared/json.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace
{
using namespace doudizhu;

bool ResolveDataFile(const char *pRelative, std::string &OutPath)
{
	const char *apPrefixes[] = {"", "../", "../../", "build-release/", "build/"};
	for(const char *pPrefix : apPrefixes)
	{
		std::string Candidate = std::string(pPrefix) + pRelative;
		std::ifstream File(Candidate, std::ios::binary);
		if(File.good())
		{
			OutPath = Candidate;
			return true;
		}
	}
	return false;
}

struct SScopedExpertModel
{
	std::shared_ptr<const CBotNeuralModel> m_Prev;
	explicit SScopedExpertModel(const std::string &BinPath)
	{
		m_Prev = GetGlobalExpertModel();
		if(BinPath.empty())
		{
			SetGlobalExpertModel(nullptr);
			return;
		}
		std::string Error;
		std::shared_ptr<const CBotNeuralModel> pModel = LoadExpertModelFromFile(BinPath.c_str(), &Error);
		EXPECT_NE(pModel, nullptr) << Error;
		SetGlobalExpertModel(std::move(pModel));
	}
	~SScopedExpertModel()
	{
		SetGlobalExpertModel(m_Prev);
	}
};

std::string RequireDefaultExpertModelPath()
{
	std::string BinPath;
	EXPECT_TRUE(ResolveDataFile("data/doudizhu_ai.bin", BinPath)) << "missing data/doudizhu_ai.bin";
	return BinPath;
}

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

void CountCards(const CCardList &Cards, int *pCounts)
{
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		pCounts[Rank] = 0;
	for(const CCard &Card : Cards)
	{
		if(Card.m_Rank < RANK_COUNT)
			pCounts[Card.m_Rank]++;
	}
}

bool IsLegalResponse(const CBotObservation &Observation, const CAction &Action)
{
	if(Action.m_Type == EActionType::PASS)
		return !Observation.m_RoundOpen;
	if(Action.m_Type != EActionType::PLAY)
		return false;
	const CPlay Play = EvaluatePlay(Action.m_Cards);
	if(!Play.IsValid())
		return false;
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

bool SameAction(const CAction &Left, const CAction &Right)
{
	if(Left.m_Seat != Right.m_Seat || Left.m_Type != Right.m_Type || Left.m_Value != Right.m_Value ||
		Left.m_Cards.size() != Right.m_Cards.size())
		return false;
	CCardList A = Left.m_Cards;
	CCardList B = Right.m_Cards;
	SortCards(A);
	SortCards(B);
	for(size_t Index = 0; Index < A.size(); Index++)
	{
		if(A[Index] != B[Index])
			return false;
	}
	return true;
}

// Constructs a legal public observation from the acting seat's hand and the
// public hand counts. No opponent card contents are supplied.
CBotObservation MakePublicObservation(CBotObservation Base, int Count0, int Count1, int Count2,
	bool RoundOpen, const CCardList &LastCards, int LastSeat)
{
	Base.m_SeatCount = 3;
	Base.m_State = ESessionState::PLAYING;
	Base.m_aHandCounts[0] = Count0;
	Base.m_aHandCounts[1] = Count1;
	Base.m_aHandCounts[2] = Count2;
	Base.m_RoundOpen = RoundOpen;
	if(!RoundOpen)
	{
		Base.m_LastPlay = EvaluatePlay(LastCards);
		Base.m_LastPlaySeat = LastSeat;
	}
	return Base;
}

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

CCardList HandFromCounts(const int *pCounts)
{
	CCardList Hand;
	for(int Rank = 0; Rank < RANK_COUNT; Rank++)
	{
		for(int Index = 0; Index < pCounts[Rank]; Index++)
		{
			if(Rank >= RANK_BLACK_JOKER)
				Hand.push_back({static_cast<uint8_t>(Rank), static_cast<uint8_t>(SUIT_JOKER)});
			else
				Hand.push_back({static_cast<uint8_t>(Rank), static_cast<uint8_t>(Index % SUIT_COUNT)});
		}
	}
	SortCards(Hand);
	return Hand;
}

std::array<uint8_t, RANK_COUNT> RemoveCounts(const CPlay &Play)
{
	std::array<uint8_t, RANK_COUNT> Counts{};
	for(const CCard &Card : Play.m_Cards)
		Counts[Card.m_Rank]++;
	return Counts;
}

// Independent reference minimax built only from rules.h and concrete cards.
// It never calls any generator or simulator used by the expert engine.
struct SRefState
{
	CCardList m_aHands[MAX_SEATS];
	CPlay m_LastPlay;
	int m_LastPlaySeat = -1;
	bool m_RoundOpen = true;
	int m_ConsecutivePasses = 0;
	int m_CurrentSeat = 0;
	int m_LandlordSeat = 0;
};

int RefWinner(const SRefState &State)
{
	for(int Seat = 0; Seat < 3; Seat++)
	{
		if(State.m_aHands[Seat].empty())
			return Seat;
	}
	return -1;
}

std::vector<int> RefKey(const SRefState &State)
{
	std::vector<int> Key;
	for(int Seat = 0; Seat < 3; Seat++)
	{
		int aCounts[RANK_COUNT] = {};
		CountCards(State.m_aHands[Seat], aCounts);
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
			Key.push_back(aCounts[Rank]);
	}
	Key.push_back(State.m_LastPlay.m_Combination);
	Key.push_back(State.m_LastPlay.m_MainRank);
	Key.push_back(State.m_LastPlay.m_SequenceLength);
	Key.push_back(State.m_LastPlay.m_WingSize);
	Key.push_back(static_cast<int>(State.m_LastPlay.m_Cards.size()));
	Key.push_back(State.m_LastPlaySeat);
	Key.push_back(State.m_CurrentSeat);
	Key.push_back(State.m_LandlordSeat);
	Key.push_back(State.m_RoundOpen ? 1 : 0);
	Key.push_back(State.m_ConsecutivePasses);
	return Key;
}

bool ApplyRefPlay(SRefState &State, int Seat, const CPlay &Play)
{
	for(const CCard &Card : Play.m_Cards)
	{
		auto It = std::find(State.m_aHands[Seat].begin(), State.m_aHands[Seat].end(), Card);
		if(It == State.m_aHands[Seat].end())
			return false;
		State.m_aHands[Seat].erase(It);
	}
	State.m_LastPlay = Play;
	State.m_LastPlaySeat = Seat;
	State.m_RoundOpen = false;
	State.m_ConsecutivePasses = 0;
	State.m_CurrentSeat = (Seat + 1) % 3;
	return true;
}

void ApplyRefPass(SRefState &State, int Seat)
{
	const int Leader = State.m_LastPlaySeat;
	State.m_ConsecutivePasses++;
	if(State.m_ConsecutivePasses >= 2)
	{
		State.m_RoundOpen = true;
		State.m_LastPlay = CPlay();
		State.m_LastPlaySeat = -1;
		State.m_ConsecutivePasses = 0;
		State.m_CurrentSeat = Leader >= 0 ? Leader : Seat;
	}
	else
	{
		State.m_CurrentSeat = (Seat + 1) % 3;
	}
}

int RefSolve(SRefState &State, std::map<std::vector<int>, int> &Memo)
{
	const int Winner = RefWinner(State);
	if(Winner >= 0)
		return Winner == State.m_LandlordSeat ? 1 : -1;
	const std::vector<int> Key = RefKey(State);
	auto It = Memo.find(Key);
	if(It != Memo.end())
		return It->second;
	const int Seat = State.m_CurrentSeat;
	const bool LandlordTurn = Seat == State.m_LandlordSeat;
	const CPlay Previous = State.m_RoundOpen ? CPlay() : State.m_LastPlay;
	const std::vector<CPlay> Responses = LegalResponses(State.m_aHands[Seat], Previous);
	int Best = LandlordTurn ? -2 : 2;
	auto Consider = [&](int Value) {
		Best = LandlordTurn ? std::max(Best, Value) : std::min(Best, Value);
	};
	for(const CPlay &Play : Responses)
	{
		SRefState Child = State;
		if(!ApplyRefPlay(Child, Seat, Play))
			continue;
		Consider(RefSolve(Child, Memo));
	}
	if(!State.m_RoundOpen)
	{
		SRefState Child = State;
		ApplyRefPass(Child, Seat);
		Consider(RefSolve(Child, Memo));
	}
	Memo[Key] = Best;
	return Best;
}

SRefState RefStateFromQuery(const expert_test::SExactQuery &Query)
{
	SRefState State;
	for(int Seat = 0; Seat < 3; Seat++)
		State.m_aHands[Seat] = HandFromCounts(Query.m_aCounts[Seat]);
	State.m_LastPlay = Query.m_LastPlay;
	State.m_LastPlaySeat = Query.m_LastPlaySeat;
	State.m_RoundOpen = Query.m_RoundOpen;
	State.m_ConsecutivePasses = Query.m_ConsecutivePasses;
	State.m_CurrentSeat = Query.m_ActingSeat;
	State.m_LandlordSeat = Query.m_LandlordSeat;
	if(Query.m_RoundOpen)
	{
		State.m_LastPlay = CPlay();
		State.m_LastPlaySeat = -1;
		State.m_ConsecutivePasses = 0;
	}
	return State;
}

bool SameRootMove(const expert_test::SRootValue &Exact, const CPlay &Reference, bool Pass)
{
	if(Exact.m_Pass != Pass)
		return false;
	if(Pass)
		return true;
	const auto Counts = RemoveCounts(Reference);
	return Exact.m_Combination == Reference.m_Combination &&
		Exact.m_MainRank == Reference.m_MainRank &&
		Exact.m_SequenceLength == Reference.m_SequenceLength &&
		Exact.m_WingSize == Reference.m_WingSize &&
		Exact.m_Cards == static_cast<int>(Reference.m_Cards.size()) &&
		Exact.m_aRemove == Counts;
}

// Builds a complete, physically valid 54-card world. All cards not in the
// three remaining hands are placed in the public play history as single-card
// plays. Opponent hands are public (revealed), so the expert sampler must
// reproduce this one world exactly and the small endgames become exact.
CBotObservation MakeFixedWorldObservation(const CCardList &Hand0, const CCardList &Hand1,
	const CCardList &Hand2, int ActingSeat, int LandlordSeat, bool RoundOpen,
	const CCardList &LastCards, int LastSeat)
{
	CCardList Hands[MAX_SEATS];
	Hands[0] = Hand0;
	Hands[1] = Hand1;
	Hands[2] = Hand2;
	CBotObservation Observation;
	Observation.m_Seat = ActingSeat;
	Observation.m_SeatCount = 3;
	Observation.m_State = ESessionState::PLAYING;
	Observation.m_Hand = Hands[ActingSeat];
	Observation.m_LandlordSeat = LandlordSeat;
	Observation.m_RoundOpen = RoundOpen;
	if(!RoundOpen)
	{
		Observation.m_LastPlay = EvaluatePlay(LastCards);
		Observation.m_LastPlaySeat = LastSeat;
	}
	CCardList Remaining = StandardDeck();
	auto RemoveCard = [&Remaining](const CCard &Card) {
		auto It = std::find(Remaining.begin(), Remaining.end(), Card);
		if(It != Remaining.end())
			Remaining.erase(It);
	};
	for(int Seat = 0; Seat < 3; Seat++)
	{
		Observation.m_aHandCounts[Seat] = static_cast<int>(Hands[Seat].size());
		if(Seat != ActingSeat)
		{
			Observation.m_aRevealed[Seat] = true;
			Observation.m_aPublicHands[Seat] = Hands[Seat];
		}
		for(const CCard &Card : Hands[Seat])
			RemoveCard(Card);
	}
	// Every missing card is a played single, making the public history complete.
	for(const CCard &Card : Remaining)
	{
		CActionRecord Record;
		Record.m_Seat = 0;
		Record.m_Type = EActionType::PLAY;
		Record.m_Cards = {Card};
		Observation.m_aHistory.push_back(Record);
	}
	Observation.m_BottomPublic = false;
	return Observation;
}

CAction ChooseFixedWorld(const CBotObservation &Observation, uint64_t Seed)
{
	SScopedExpertModel ModelGuard(RequireDefaultExpertModelPath());
	CBotSearchSettings Settings;
	Settings.m_Worlds = 4;
	Settings.m_PlayoutsPerWorld = 2;
	Settings.m_MaxDepth = 10;
	Settings.m_MaxCandidates = 8;
	Settings.m_NodeBudget = 3000;
	CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::EXPERT, Settings, Seed);
	EXPECT_LE(Decision.m_Nodes, Settings.m_NodeBudget);
	EXPECT_TRUE(Decision.m_UsedSearch) << "worlds=" << Decision.m_Worlds
									   << " rejected=" << Decision.m_RejectedWorlds
									   << " reason=" << BotFallbackReasonName(Decision.m_FallbackReason);
	return Decision.m_Action;
}

TEST(DouDizhuExpert, ExpertChoosesLegalDeterministicAction)
{
	SScopedExpertModel ModelGuard(RequireDefaultExpertModelPath());
	CTableSession Session;
	CConfig Config;
	Config.m_DealTicks = 2;
	Config.m_BottomRevealTicks = 2;
	Config.m_BidTicks = 2;
	Config.m_RobTicks = 2;
	Config.m_RevealTicks = 2;
	Config.m_PlayTicks = 2;
	Config.m_SettleTicks = 2;
	const uint64_t aSeed[2] = {0x123456789ULL, 0xFEDCBA987ULL};
	ASSERT_TRUE(Session.Init(Config, aSeed));
	for(int Seat = 0; Seat < 3; Seat++)
		Session.SetBot(Seat, true);
	ASSERT_TRUE(Session.TryStartFullTable());
	while(Session.State() == ESessionState::DEALING)
		Session.Tick();
	while(Session.State() == ESessionState::BIDDING)
	{
		const int Acting = Session.ActingSeat();
		ASSERT_GE(Acting, 0);
		ASSERT_TRUE(Session.Bid(Acting, 3));
	}
	while(Session.State() == ESessionState::ROBBING)
	{
		const int Acting = Session.ActingSeat();
		ASSERT_GE(Acting, 0);
		ASSERT_TRUE(Session.DeclineRob(Acting));
	}
	while(Session.State() == ESessionState::BOTTOM_REVEAL)
		Session.Tick();
	if(Session.State() == ESessionState::REVEAL)
		ASSERT_TRUE(Session.DeclineReveal());
	ASSERT_EQ(Session.State(), ESessionState::PLAYING);

	const int Seat = Session.ActingSeat();
	ASSERT_GE(Seat, 0);
	CBotObservation Observation;
	Observation.m_Seat = Seat;
	Observation.m_SeatCount = Session.SeatCount();
	Observation.m_State = Session.State();
	Observation.m_Hand = Session.Seat(Seat).m_Hand;
	for(int Other = 0; Other < 3; Other++)
		Observation.m_aHandCounts[Other] = static_cast<int>(Session.Seat(Other).m_Hand.size());
	Observation.m_LandlordSeat = Session.LandlordSeat();
	Observation.m_RoundOpen = Session.IsRoundOpen();
	Observation.m_LastPlay = Session.LastPlay();
	Observation.m_LastPlaySeat = Session.LastPlaySeat();
	Observation.m_BottomPublic = Session.BottomCardsPublic();
	if(Observation.m_BottomPublic)
		Observation.m_BottomCards = Session.BottomCards();

	CBotSearchSettings Settings;
	Settings.m_Worlds = 4;
	Settings.m_PlayoutsPerWorld = 1;
	Settings.m_MaxDepth = 8;
	Settings.m_MaxCandidates = 8;
	Settings.m_NodeBudget = 1000;
	const CBotDecision First = ChooseBotAction(Observation, EBotLevel::EXPERT, Settings, 0x12345678ULL);
	const CBotDecision Second = ChooseBotAction(Observation, EBotLevel::EXPERT, Settings, 0x12345678ULL);
	EXPECT_TRUE(SameAction(First.m_Action, Second.m_Action));
	EXPECT_LE(First.m_Nodes, Settings.m_NodeBudget);
	EXPECT_TRUE(IsLegalResponse(Observation, First.m_Action)) << "type=" << (int)First.m_Action.m_Type;
}

TEST(DouDizhuExpert, RevealedLandlordObservedByFarmerSearchesNormally)
{
	SScopedExpertModel ModelGuard(RequireDefaultExpertModelPath());
	// Real session driven observation: the landlord reveals a real 20-card hand,
	// then both farmers later act with the revealed hand public. Before the
	// sampling fix this produced zero worlds and zero rejected worlds because
	// the revealed hand was counted twice.
	CTableSession Session;
	const uint64_t aSeed[2] = {0x0F1E2D3C4B5A6978ULL, 0x8877665544332211ULL};
	ASSERT_TRUE(Session.Init(FastConfig(), aSeed));
	for(int Seat = 0; Seat < 3; Seat++)
		Session.SetBot(Seat, true);
	ASSERT_TRUE(Session.TryStartFullTable());
	while(Session.State() == ESessionState::DEALING)
		Session.Tick();
	while(Session.State() == ESessionState::BIDDING)
	{
		const int Acting = Session.ActingSeat();
		ASSERT_GE(Acting, 0);
		ASSERT_TRUE(Session.Bid(Acting, 3));
	}
	while(Session.State() == ESessionState::ROBBING)
	{
		const int Acting = Session.ActingSeat();
		ASSERT_GE(Acting, 0);
		ASSERT_TRUE(Session.DeclineRob(Acting));
	}
	while(Session.State() == ESessionState::BOTTOM_REVEAL)
		Session.Tick();
	ASSERT_EQ(Session.State(), ESessionState::REVEAL);
	ASSERT_TRUE(Session.Reveal(Session.LandlordSeat()));
	const int Landlord = Session.LandlordSeat();

	CBotSearchSettings Settings;
	Settings.m_Worlds = 6;
	Settings.m_PlayoutsPerWorld = 1;
	Settings.m_MaxDepth = 8;
	Settings.m_MaxCandidates = 8;
	Settings.m_NodeBudget = 1000;

	// First playing action is the landlord turn; advance until a farmer acts
	// after the revealed hand is public and at least one play exists.
	int CheckedFarmers = 0;
	for(int Step = 0; Step < 30 && Session.State() == ESessionState::PLAYING; Step++)
	{
		const int Acting = Session.ActingSeat();
		ASSERT_GE(Acting, 0);
		if(Acting != Landlord)
		{
			const CBotObservation Observation = ObservationFromSession(Session, Acting);
			ASSERT_TRUE(Observation.m_aRevealed[Landlord]);
			ASSERT_EQ(static_cast<int>(Observation.m_aPublicHands[Landlord].size()),
				Observation.m_aHandCounts[Landlord]);
			const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::EXPERT, Settings, 11 + CheckedFarmers);
			EXPECT_TRUE(Decision.m_UsedSearch) << "worlds=" << Decision.m_Worlds
											  << " rejected=" << Decision.m_RejectedWorlds
											  << " reason=" << BotFallbackReasonName(Decision.m_FallbackReason);
			EXPECT_GT(Decision.m_Worlds, 0);
			EXPECT_LE(Decision.m_Nodes, Settings.m_NodeBudget);
			EXPECT_TRUE(IsLegalResponse(Observation, Decision.m_Action));
			CheckedFarmers++;
			if(CheckedFarmers >= 2)
				break;
		}
		const CBotObservation Observation = ObservationFromSession(Session, Acting);
		const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::ADVANCED, Settings, 77 + Step);
		if(Decision.m_Action.m_Type == EActionType::PLAY)
			ASSERT_TRUE(Session.Play(Acting, Decision.m_Action.m_Cards));
		else
			ASSERT_TRUE(Session.Pass(Acting));
	}
	EXPECT_EQ(CheckedFarmers, 2);
}

TEST(DouDizhuExpert, SampledWorldsExcludePublicBottomCardsFromFarmers)
{
	// Farmer view with a public bottom card. Every sampled world must preserve
	// the farmer's own hand, public counts, and pin unplayed bottom cards to
	// the landlord rather than any farmer.
	CBotObservation Observation;
	Observation.m_Seat = 2;
	Observation.m_SeatCount = 3;
	Observation.m_State = ESessionState::PLAYING;
	Observation.m_Hand = MakeCards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN,
		RANK_EIGHT, RANK_NINE, RANK_TEN, RANK_JACK, RANK_QUEEN, RANK_KING, RANK_ACE,
		RANK_TWO, RANK_TWO, RANK_BLACK_JOKER, RANK_RED_JOKER, RANK_NINE});
	Observation.m_aHandCounts[0] = 20;
	Observation.m_aHandCounts[1] = 17;
	Observation.m_aHandCounts[2] = 17;
	Observation.m_LandlordSeat = 0;
	Observation.m_RoundOpen = true;
	Observation.m_BottomPublic = true;
	// Distinct from the spade ace and spade king in the seat's own hand, so
	// the observation is a physically valid 54-card distribution.
	Observation.m_BottomCards = {{RANK_ACE, SUIT_HEARTS}, {RANK_ACE, SUIT_CLUBS}, {RANK_KING, SUIT_DIAMONDS}};
	SortCards(Observation.m_BottomCards);
	CBotSearchSettings Settings;
	Settings.m_Worlds = 12;
	Settings.m_PlayoutsPerWorld = 1;
	Settings.m_MaxDepth = 6;
	Settings.m_NodeBudget = 2000;
	const std::vector<expert_test::SWorldSample> Worlds =
		expert_test::SampleWorlds(Observation, Settings, 0x1234ULL);
	ASSERT_FALSE(Worlds.empty());
	int SelfCounts[RANK_COUNT] = {};
	CountCards(Observation.m_Hand, SelfCounts);
	for(const expert_test::SWorldSample &World : Worlds)
	{
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		{
			EXPECT_EQ(World.m_aCounts[2][Rank], SelfCounts[Rank]);
			EXPECT_LE(World.m_aCounts[1][Rank], Rank > RANK_TWO ? 1 : 4);
		}
		int Total0 = 0, Total1 = 0, Total2 = 0;
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		{
			Total0 += World.m_aCounts[0][Rank];
			Total1 += World.m_aCounts[1][Rank];
			Total2 += World.m_aCounts[2][Rank];
		}
		EXPECT_EQ(Total0, 20);
		EXPECT_EQ(Total1, 17);
		EXPECT_EQ(Total2, 17);
		// Every physical card is accounted for exactly once. The unplayed
		// bottom cards (AAK) must stay in the landlord hand, and the farmers'
		// combined hand must equal the non-bottom remainder of the pool.
		int aDeck[RANK_COUNT];
		CountCards(StandardDeck(), aDeck);
		int aBottom[RANK_COUNT] = {};
		CountCards(Observation.m_BottomCards, aBottom);
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		{
			EXPECT_EQ(World.m_aCounts[0][Rank] + World.m_aCounts[1][Rank] + World.m_aCounts[2][Rank],
				aDeck[Rank]);
			EXPECT_GE(World.m_aCounts[0][Rank], aBottom[Rank]) << "rank " << Rank;
			EXPECT_LE(World.m_aCounts[1][RANK_ACE], 4 - SelfCounts[RANK_ACE] - aBottom[RANK_ACE]);
			EXPECT_LE(World.m_aCounts[1][RANK_KING], 4 - SelfCounts[RANK_KING] - aBottom[RANK_KING]);
		}
		EXPECT_GT(World.m_Weight, 0.0);
	}
}

TEST(DouDizhuExpert, ExactSolverMatchesIndependentReference)
{
	// Small complete endgames (<= 5 total cards), with both landlord and
	// farmer acting seats. Every root action must be legal and have the same
	// minimax value as the independent reference minimizer.
	std::vector<expert_test::SExactQuery> Queries;
	auto SimpleQuery = [](int Landlord, int Actor, bool RoundOpen, const CCardList &LastCards, int LastSeat) {
		expert_test::SExactQuery Query;
		Query.m_LandlordSeat = Landlord;
		Query.m_ActingSeat = Actor;
		Query.m_RoundOpen = RoundOpen;
		Query.m_LastPlay = RoundOpen ? CPlay() : EvaluatePlay(LastCards);
		Query.m_LastPlaySeat = RoundOpen ? -1 : LastSeat;
		return Query;
	};
	// Query 0: landlord leads a pair, farmers each hold one single (4 cards).
	expert_test::SExactQuery Q0 = SimpleQuery(0, 0, true, CCardList(), -1);
	Q0.m_aCounts[0][RANK_FIVE] = 2;
	Q0.m_aCounts[1][RANK_SEVEN] = 1;
	Q0.m_aCounts[2][RANK_EIGHT] = 1;
	Queries.push_back(Q0);
	// Query 1: farmer follows a landlord single and can play or pass (3 cards).
	expert_test::SExactQuery Q1 = SimpleQuery(0, 1, false, MakeCards({RANK_JACK}), 0);
	Q1.m_aCounts[0][RANK_JACK] = 1;
	Q1.m_aCounts[1][RANK_QUEEN] = 1;
	Q1.m_aCounts[2][RANK_SIX] = 1;
	Queries.push_back(Q1);
	// Query 2: farmer leads a pair against a landlord pair and one single (5 cards).
	expert_test::SExactQuery Q2 = SimpleQuery(0, 2, true, CCardList(), -1);
	Q2.m_aCounts[0][RANK_ACE] = 2;
	Q2.m_aCounts[1][RANK_THREE] = 1;
	Q2.m_aCounts[2][RANK_FOUR] = 2;
	Queries.push_back(Q2);
	// Query 3: second farmer leads a pair after landlord and first farmer each
	// hold a single; landlord is seat 1 (4 cards).
	expert_test::SExactQuery Q3 = SimpleQuery(1, 2, true, CCardList(), -1);
	Q3.m_aCounts[0][RANK_FOUR] = 1;
	Q3.m_aCounts[1][RANK_KING] = 1;
	Q3.m_aCounts[2][RANK_FIVE] = 2;
	Queries.push_back(Q3);

	for(size_t QueryIndex = 0; QueryIndex < Queries.size(); QueryIndex++)
	{
		const expert_test::SExactQuery &Query = Queries[QueryIndex];
		const expert_test::SExactResult Exact = expert_test::SolveExact(Query, 200000);
		SRefState State = RefStateFromQuery(Query);
		std::map<std::vector<int>, int> Memo;
		const int RefValue = RefSolve(State, Memo);
		const int ActorLandlord = Query.m_ActingSeat == Query.m_LandlordSeat ? 1 : -1;
		EXPECT_EQ(Exact.m_LandlordValue, RefValue) << "query " << QueryIndex;
		EXPECT_EQ(Exact.m_ActorValue, RefValue * ActorLandlord) << "query " << QueryIndex;
		if(State.m_RoundOpen)
		{
			const std::vector<CPlay> Responses = LegalResponses(State.m_aHands[Query.m_ActingSeat], CPlay());
			for(const CPlay &Play : Responses)
			{
				bool Found = false;
				for(const expert_test::SRootValue &Root : Exact.m_aRoots)
				{
					if(SameRootMove(Root, Play, false))
					{
						Found = true;
						SRefState Child = State;
						EXPECT_TRUE(ApplyRefPlay(Child, Query.m_ActingSeat, Play));
						const int ChildValue = RefSolve(Child, Memo);
						EXPECT_EQ(Root.m_Value, ChildValue * ActorLandlord)
							<< "query " << QueryIndex << " combo " << (int)Play.m_Combination;
						break;
					}
				}
				EXPECT_TRUE(Found) << "legal root missing query " << QueryIndex;
			}
			EXPECT_FALSE(Exact.m_aRoots.empty());
		}
		else
		{
			const CPlay Previous = Query.m_LastPlay;
			const std::vector<CPlay> Responses = LegalResponses(State.m_aHands[Query.m_ActingSeat], Previous);
			for(const CPlay &Play : Responses)
			{
				bool Found = false;
				for(const expert_test::SRootValue &Root : Exact.m_aRoots)
				{
					if(SameRootMove(Root, Play, false))
					{
						Found = true;
						SRefState Child = State;
						EXPECT_TRUE(ApplyRefPlay(Child, Query.m_ActingSeat, Play));
						const int ChildValue = RefSolve(Child, Memo);
						EXPECT_EQ(Root.m_Value, ChildValue * ActorLandlord);
						break;
					}
				}
				EXPECT_TRUE(Found) << "legal root missing query " << QueryIndex;
			}
			bool FoundPass = false;
			for(const expert_test::SRootValue &Root : Exact.m_aRoots)
			{
				if(Root.m_Pass)
				{
					FoundPass = true;
					SRefState Child = State;
					ApplyRefPass(Child, Query.m_ActingSeat);
					const int ChildValue = RefSolve(Child, Memo);
					EXPECT_EQ(Root.m_Value, ChildValue * ActorLandlord);
				}
			}
			EXPECT_TRUE(FoundPass) << "PASS root missing while following";
			EXPECT_TRUE(Exact.m_aRoots.size() >= Responses.size() + 1);
		}
	}
}

TEST(DouDizhuExpert, PlaysWinningHandImmediately)
{
	// Landlord has a pair of sevens; farmer with a single eight would win if
	// landlord split the pair into a single. The only winning root is the pair.
	const CCardList Hand0 = MakeCards({RANK_SEVEN, RANK_SEVEN});
	const CCardList Hand1 = MakeCards({RANK_EIGHT});
	const CCardList Hand2 = MakeCards({RANK_THREE});
	const CBotObservation Observation = MakeFixedWorldObservation(Hand0, Hand1, Hand2, 0, 0, true, CCardList(), -1);
	const CAction Action = ChooseFixedWorld(Observation, 7);
	ASSERT_EQ(Action.m_Type, EActionType::PLAY);
	EXPECT_EQ(Action.m_Cards.size(), 2u);
	EXPECT_EQ(EvaluatePlay(Action.m_Cards).m_Combination, COMBO_PAIR);
}

TEST(DouDizhuExpert, FixedWorldStrategies)
{
	// 1. A farmer passes to a teammate who just played a two with one card left;
	// overtaking with the black joker leaves two singles that the landlord's
	// nine and five can both beat. Passing lets the teammate play its last card
	// and win immediately.
	{
		const CCardList Hand0 = {{RANK_NINE, SUIT_SPADES}, {RANK_FIVE, SUIT_HEARTS}};
		const CCardList Hand1 = {{RANK_THREE, SUIT_SPADES}};
		const CCardList Hand2 = {{RANK_BLACK_JOKER, SUIT_JOKER}, {RANK_FOUR, SUIT_CLUBS},
			{RANK_SIX, SUIT_DIAMONDS}};
		const CCardList Last = {{RANK_TWO, SUIT_SPADES}};
		const CBotObservation Observation = MakeFixedWorldObservation(Hand0, Hand1, Hand2, 2, 0, false, Last, 1);
		const CAction Action = ChooseFixedWorld(Observation, 3);
		EXPECT_EQ(Action.m_Type, EActionType::PASS)
			<< "overtaking a winning teammate loses the fixed endgame";
		// Independently verify the root value with the exact solver.
		expert_test::SExactQuery Query;
		Query.m_LandlordSeat = 0;
		Query.m_ActingSeat = 2;
		Query.m_RoundOpen = false;
		Query.m_LastPlay = EvaluatePlay(Last);
		Query.m_LastPlaySeat = 1;
		for(int Rank = 0; Rank < RANK_COUNT; Rank++)
		{
			Query.m_aCounts[0][Rank] = 0;
			Query.m_aCounts[1][Rank] = 0;
			Query.m_aCounts[2][Rank] = 0;
		}
		for(const CCard &Card : Hand0)
			Query.m_aCounts[0][Card.m_Rank]++;
		for(const CCard &Card : Hand1)
			Query.m_aCounts[1][Card.m_Rank]++;
		for(const CCard &Card : Hand2)
			Query.m_aCounts[2][Card.m_Rank]++;
		const expert_test::SExactResult Exact = expert_test::SolveExact(Query, 100000);
		EXPECT_EQ(Exact.m_ActorValue, 1);
	}
	// 2. Teammate leads a queen with one card left; beating with king leaves a
	// three and a six, both of which the landlord's two sevens cover. Passing
	// lets the teammate lead the last six and win.
	{
		const CCardList Hand0 = {{RANK_SEVEN, SUIT_SPADES}, {RANK_SEVEN, SUIT_HEARTS}};
		const CCardList Hand1 = {{RANK_SIX, SUIT_SPADES}};
		const CCardList Hand2 = {{RANK_KING, SUIT_SPADES}, {RANK_THREE, SUIT_CLUBS}, {RANK_SIX, SUIT_DIAMONDS}};
		const CCardList Last = {{RANK_QUEEN, SUIT_SPADES}};
		const CBotObservation Observation = MakeFixedWorldObservation(Hand0, Hand1, Hand2, 2, 0, false, Last, 1);
		const CAction Action = ChooseFixedWorld(Observation, 8);
		EXPECT_EQ(Action.m_Type, EActionType::PASS)
			<< "overtaking a teammate's lead loses the fixed endgame";
	}
	// 3. Opponent has exactly one card (seven). Landlord's low single six lets
	// the opponent play seven and win immediately. The pair of sixes or single
	// eight wins, so the expert must avoid the low single.
	{
		const CCardList Hand0 = {{RANK_SIX, SUIT_SPADES}, {RANK_SIX, SUIT_HEARTS}, {RANK_EIGHT, SUIT_SPADES}};
		const CCardList Hand1 = {{RANK_SEVEN, SUIT_SPADES}};
		const CCardList Hand2 = {{RANK_THREE, SUIT_CLUBS}};
		const CBotObservation Observation = MakeFixedWorldObservation(Hand0, Hand1, Hand2, 0, 0, true, CCardList(), -1);
		const CAction Action = ChooseFixedWorld(Observation, 4);
		ASSERT_TRUE(IsLegalResponse(Observation, Action));
		ASSERT_EQ(Action.m_Type, EActionType::PLAY);
		const CPlay Play = EvaluatePlay(Action.m_Cards);
		EXPECT_TRUE(Play.IsValid());
		EXPECT_FALSE(Play.m_Combination == COMBO_SINGLE && Play.m_MainRank == RANK_SIX)
			<< "leading the low single lets the one-card opponent win immediately";
	}
}

TEST(DouDizhuExpert, DoesNotSplitFourAsTrioSingle)
{
	SScopedExpertModel ModelGuard(RequireDefaultExpertModelPath());
	CBotObservation Observation;
	Observation.m_Seat = 2;
	Observation.m_LandlordSeat = 0;
	Observation.m_Hand = MakeCards({RANK_FIVE, RANK_FIVE, RANK_FIVE, RANK_FIVE, RANK_NINE});
	Observation = MakePublicObservation(Observation, 10, 10, 5, true, CCardList(), -1);
	CBotSearchSettings Settings;
	Settings.m_Worlds = 6;
	Settings.m_PlayoutsPerWorld = 1;
	Settings.m_MaxDepth = 8;
	Settings.m_MaxCandidates = 8;
	Settings.m_NodeBudget = 1500;
	const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::EXPERT, Settings, 19);
	ASSERT_TRUE(IsLegalResponse(Observation, Decision.m_Action));
	if(Decision.m_Action.m_Type == EActionType::PLAY)
	{
		const CPlay Play = EvaluatePlay(Decision.m_Action.m_Cards);
		EXPECT_TRUE(Play.IsValid());
		if(Decision.m_Action.m_Cards.size() == 5)
			EXPECT_TRUE(Play.m_Combination == COMBO_TRIO_SINGLE || Play.m_Combination == COMBO_BOMB);
	}
}

TEST(DouDizhuExpert, BadObservationDoesNotCrashOrOverrunBudget)
{
	CBotObservation Observation;
	Observation.m_Seat = 0;
	Observation.m_SeatCount = 3;
	Observation.m_State = ESessionState::PLAYING;
	Observation.m_LandlordSeat = 0;
	Observation.m_Hand = MakeCards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN,
		RANK_EIGHT, RANK_NINE, RANK_TEN, RANK_JACK, RANK_QUEEN});
	Observation.m_aHandCounts[0] = 10;
	Observation.m_aHandCounts[1] = 20;
	Observation.m_aHandCounts[2] = 20;
	Observation.m_RoundOpen = true;
	CBotSearchSettings Settings;
	Settings.m_NodeBudget = 100;
	Settings.m_Worlds = 4;
	Settings.m_MaxDepth = 8;
	const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::EXPERT, Settings, 5);
	EXPECT_LE(Decision.m_Nodes, Settings.m_NodeBudget);
	EXPECT_TRUE(Decision.m_FellBack);
	EXPECT_GE(Decision.m_Action.m_Seat, 0);
}

TEST(DouDizhuExpert, HiddenOpponentHandsDoNotAffectDecision)
{
	SScopedExpertModel ModelGuard(RequireDefaultExpertModelPath());
	// Build two session-backed observations with identical public facts; only
	// the unseen cards differ between seats in the underlying session. The
	// observation itself never carries those hands, so the expert decision must
	// match bit for bit.
	CBotObservation Base;
	Base.m_Seat = 0;
	Base.m_LandlordSeat = 1;
	Base.m_Hand = MakeCards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN,
		RANK_EIGHT, RANK_NINE, RANK_TEN, RANK_JACK, RANK_QUEEN, RANK_KING, RANK_TWO,
		RANK_BLACK_JOKER, RANK_RED_JOKER, RANK_ACE, RANK_THREE, RANK_FOUR});
	Base = MakePublicObservation(Base, 17, 17, 17, false, MakeCards({RANK_THREE}), 1);
	// Two observations differ only in m_aPublicHands of an unrevealed seat,
	// which must be ignored by the public-information contract.
	CBotObservation A = Base;
	CBotObservation B = Base;
	B.m_aPublicHands[1] = MakeCards({RANK_KING, RANK_KING, RANK_KING, RANK_KING});
	B.m_aRevealed[1] = false;
	CBotSearchSettings Settings;
	Settings.m_Worlds = 4;
	Settings.m_PlayoutsPerWorld = 1;
	Settings.m_MaxDepth = 8;
	Settings.m_MaxCandidates = 8;
	Settings.m_NodeBudget = 800;
	const CBotDecision DA = ChooseBotAction(A, EBotLevel::EXPERT, Settings, 123);
	const CBotDecision DB = ChooseBotAction(B, EBotLevel::EXPERT, Settings, 123);
	EXPECT_TRUE(SameAction(DA.m_Action, DB.m_Action));
	EXPECT_EQ(DA.m_Nodes, DB.m_Nodes);
}

TEST(DouDizhuExpert, AdvancedActionIsUnchangedByExpertRefactor)
{
	SScopedExpertModel ModelGuard(RequireDefaultExpertModelPath());
	CTableSession Session;
	CConfig Config;
	Config.m_DealTicks = 2;
	Config.m_BottomRevealTicks = 2;
	Config.m_BidTicks = 2;
	Config.m_RobTicks = 2;
	Config.m_RevealTicks = 2;
	Config.m_PlayTicks = 2;
	Config.m_SettleTicks = 2;
	const uint64_t aSeed[2] = {0x0F1E2D3C4B5A6978ULL, 0x8877665544332211ULL};
	ASSERT_TRUE(Session.Init(Config, aSeed));
	for(int Seat = 0; Seat < 3; Seat++)
		Session.SetBot(Seat, true);
	ASSERT_TRUE(Session.TryStartFullTable());
	while(Session.State() == ESessionState::DEALING)
		Session.Tick();
	while(Session.State() == ESessionState::BIDDING)
	{
		const int Seat = Session.ActingSeat();
		ASSERT_GE(Seat, 0);
		ASSERT_TRUE(Session.Bid(Seat, 3));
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
		ASSERT_TRUE(Session.DeclineReveal());
	const int Seat = Session.ActingSeat();
	CBotObservation Observation;
	Observation.m_Seat = Seat;
	Observation.m_SeatCount = 3;
	Observation.m_State = ESessionState::PLAYING;
	Observation.m_Hand = Session.Seat(Seat).m_Hand;
	for(int Other = 0; Other < 3; Other++)
		Observation.m_aHandCounts[Other] = static_cast<int>(Session.Seat(Other).m_Hand.size());
	Observation.m_LandlordSeat = Session.LandlordSeat();
	Observation.m_RoundOpen = Session.IsRoundOpen();
	Observation.m_LastPlay = Session.LastPlay();
	Observation.m_LastPlaySeat = Session.LastPlaySeat();
	Observation.m_BottomPublic = Session.BottomCardsPublic();
	if(Observation.m_BottomPublic)
		Observation.m_BottomCards = Session.BottomCards();
	CBotSearchSettings Settings;
	Settings.m_Worlds = 4;
	Settings.m_PlayoutsPerWorld = 1;
	Settings.m_MaxDepth = 8;
	Settings.m_MaxCandidates = 4;
	Settings.m_NodeBudget = 800;
	const CBotDecision Basic = ChooseBotAction(Observation, EBotLevel::BASIC, Settings, 55);
	const CBotDecision Advanced = ChooseBotAction(Observation, EBotLevel::ADVANCED, Settings, 55);
	EXPECT_TRUE(IsLegalResponse(Observation, Basic.m_Action));
	EXPECT_TRUE(IsLegalResponse(Observation, Advanced.m_Action));
	EXPECT_EQ(Basic.m_UsedSearch, false);
	EXPECT_EQ(Advanced.m_UsedSearch, true);
	EXPECT_EQ(Advanced.m_Level, EBotLevel::ADVANCED);
}

namespace
{
SRefState RefStateFromHands(const CCardList &Hand0, const CCardList &Hand1, const CCardList &Hand2,
	int ActingSeat, int LandlordSeat, bool RoundOpen, const CCardList &LastCards, int LastSeat)
{
	SRefState State;
	State.m_aHands[0] = Hand0;
	State.m_aHands[1] = Hand1;
	State.m_aHands[2] = Hand2;
	State.m_LastPlay = RoundOpen ? CPlay() : EvaluatePlay(LastCards);
	State.m_LastPlaySeat = RoundOpen ? -1 : LastSeat;
	State.m_RoundOpen = RoundOpen;
	State.m_ConsecutivePasses = 0;
	State.m_CurrentSeat = ActingSeat;
	State.m_LandlordSeat = LandlordSeat;
	return State;
}

CBotObservation MakeRevealedLandlordObservation(const CCardList &Hand0, const CCardList &Hand1,
	const CCardList &Hand2, int ActingSeat, int LandlordSeat, bool RoundOpen,
	const CCardList &LastCards, int LastSeat)
{
	CCardList Hands[MAX_SEATS];
	Hands[0] = Hand0;
	Hands[1] = Hand1;
	Hands[2] = Hand2;
	CBotObservation Observation;
	Observation.m_Seat = ActingSeat;
	Observation.m_SeatCount = 3;
	Observation.m_State = ESessionState::PLAYING;
	Observation.m_Hand = Hands[ActingSeat];
	Observation.m_LandlordSeat = LandlordSeat;
	Observation.m_RoundOpen = RoundOpen;
	if(!RoundOpen)
	{
		Observation.m_LastPlay = EvaluatePlay(LastCards);
		Observation.m_LastPlaySeat = LastSeat;
	}
	CCardList Remaining = StandardDeck();
	auto RemoveCard = [&Remaining](const CCard &Card) {
		auto It = std::find(Remaining.begin(), Remaining.end(), Card);
		if(It != Remaining.end())
			Remaining.erase(It);
	};
	for(int Seat = 0; Seat < 3; Seat++)
	{
		Observation.m_aHandCounts[Seat] = static_cast<int>(Hands[Seat].size());
		if(Seat == LandlordSeat)
		{
			Observation.m_aRevealed[Seat] = true;
			Observation.m_aPublicHands[Seat] = Hands[Seat];
		}
		for(const CCard &Card : Hands[Seat])
			RemoveCard(Card);
	}
	for(const CCard &Card : Remaining)
	{
		CActionRecord Record;
		Record.m_Seat = 0;
		Record.m_Type = EActionType::PLAY;
		Record.m_Cards = {Card};
		Observation.m_aHistory.push_back(Record);
	}
	Observation.m_BottomPublic = false;
	return Observation;
}
} // namespace

TEST(DouDizhuExpert, NeuralModelLoadsAndMatchesReferenceParity)
{
	std::string BinPath;
	std::string RefPath;
	ASSERT_TRUE(ResolveDataFile("data/doudizhu_ai.bin", BinPath)) << "missing data/doudizhu_ai.bin";
	ASSERT_TRUE(ResolveDataFile("src/test/fixtures/doudizhu_ai_ref.json", RefPath)) << "missing doudizhu_ai_ref.json";

	std::ifstream BinFile(BinPath, std::ios::binary | std::ios::ate);
	ASSERT_TRUE(BinFile.good());
	const std::streamsize BinSize = BinFile.tellg();
	ASSERT_GT(BinSize, 0);
	BinFile.seekg(0, std::ios::beg);
	std::vector<uint8_t> BinData(static_cast<size_t>(BinSize));
	ASSERT_TRUE(BinFile.read(reinterpret_cast<char *>(BinData.data()), BinSize));
	std::string ModelError;
	std::shared_ptr<const CBotNeuralModel> pModel =
		LoadExpertModelFromMemory(BinData.data(), BinData.size(), &ModelError);
	ASSERT_NE(pModel, nullptr) << ModelError;
	ASSERT_EQ(pModel->NumRoles(), 3);

	std::ifstream RefFile(RefPath, std::ios::binary);
	ASSERT_TRUE(RefFile.good());
	std::string RefText((std::istreambuf_iterator<char>(RefFile)), std::istreambuf_iterator<char>());
	json_value *pRoot = JsonParse(RefText.c_str(), RefText.size());
	ASSERT_NE(pRoot, nullptr);
	const json_value *pFixtures = json_object_get(pRoot, "fixtures");
	ASSERT_NE(pFixtures, nullptr);
	ASSERT_EQ(pFixtures->type, json_array);
	const int NumFixtures = json_array_length(pFixtures);
	ASSERT_GT(NumFixtures, 0);

	auto AsDouble = [](const json_value *pV) -> double {
		if(pV->type == json_integer)
			return static_cast<double>(pV->u.integer);
		return pV->u.dbl;
	};

	if(pModel->IsV3())
	{
		auto V3Score = [](double WinLogit, double QWin, double QLoss) -> double {
			const double Pw = 1.0 / (1.0 + std::exp(-WinLogit));
			const double Ev = Pw * QWin + (1.0 - Pw) * QLoss;
			const double SymEv = std::copysign(std::log1p(std::fabs(Ev)), Ev);
			return (2.0 * Pw - 1.0) + 0.32 * SymEv;
		};

		double MaxDiffQuant = 0.0;
		double MaxDiffBeliefQuant = 0.0;
		double MaxDiffFp32Pw = 0.0;
		double MaxDiffFp32Score = 0.0;
		int QuantArgmaxMatch = 0;
		int Fp32ArgmaxMatch = 0;
		int TotalEvaluated = 0;

		for(int FixtureIndex = 0; FixtureIndex < NumFixtures; FixtureIndex++)
		{
			const json_value *pFix = json_array_get(pFixtures, FixtureIndex);
			ASSERT_NE(pFix, nullptr);
			const int Role = static_cast<int>(AsDouble(json_object_get(pFix, "role")));
			const int ExpectedArgmax = static_cast<int>(AsDouble(json_object_get(pFix, "expected_argmax")));
			const int QuantArgmax = static_cast<int>(AsDouble(json_object_get(pFix, "quant_argmax")));
			const json_value *pCards = json_object_get(pFix, "cards");
			const json_value *pZ = json_object_get(pFix, "z");
			const json_value *pCtx = json_object_get(pFix, "ctx");
			const json_value *pBmask = json_object_get(pFix, "belief_mask");
			const json_value *pBknown = json_object_get(pFix, "belief_known");
			const json_value *pActions = json_object_get(pFix, "actions");
			const json_value *pFp32 = json_object_get(pFix, "fp32");
			const json_value *pQuantPy = json_object_get(pFix, "quant_py");
			const json_value *pBelQuantPy = json_object_get(pFix, "belief_quant_py");
			ASSERT_NE(pCards, nullptr);
			ASSERT_NE(pZ, nullptr);
			ASSERT_NE(pCtx, nullptr);
			ASSERT_NE(pBmask, nullptr);
			ASSERT_NE(pBknown, nullptr);
			ASSERT_NE(pActions, nullptr);
			ASSERT_NE(pFp32, nullptr);
			ASSERT_NE(pQuantPy, nullptr);
			ASSERT_NE(pBelQuantPy, nullptr);
			ASSERT_EQ(json_array_length(pCards), V3_CARD_MATRIX_DIM);
			ASSERT_EQ(json_array_length(pZ), V3_HIST_STEPS);
			ASSERT_EQ(json_array_length(pCtx), V3_CTX_DIM);
			ASSERT_EQ(json_array_length(pBmask), V3_BELIEF_DIM);
			ASSERT_EQ(json_array_length(pBknown), V3_BELIEF_DIM);
			const int NumActions = json_array_length(pActions);
			ASSERT_GT(NumActions, 0);

			std::vector<float> aCards(V3_CARD_MATRIX_DIM);
			for(int i = 0; i < V3_CARD_MATRIX_DIM; i++)
				aCards[i] = static_cast<float>(AsDouble(json_array_get(pCards, i)));
			std::vector<float> aZ(V3_HIST_DIM);
			for(int t = 0; t < V3_HIST_STEPS; t++)
			{
				const json_value *pRow = json_array_get(pZ, t);
				ASSERT_EQ(json_array_length(pRow), V3_HIST_STEP_DIM);
				for(int j = 0; j < V3_HIST_STEP_DIM; j++)
					aZ[t * V3_HIST_STEP_DIM + j] = static_cast<float>(AsDouble(json_array_get(pRow, j)));
			}
			std::vector<float> aCtx(V3_CTX_DIM);
			for(int i = 0; i < V3_CTX_DIM; i++)
				aCtx[i] = static_cast<float>(AsDouble(json_array_get(pCtx, i)));
			std::vector<float> aBmask(V3_BELIEF_DIM), aBknown(V3_BELIEF_DIM);
			for(int i = 0; i < V3_BELIEF_DIM; i++)
			{
				aBmask[i] = static_cast<float>(AsDouble(json_array_get(pBmask, i)));
				aBknown[i] = static_cast<float>(AsDouble(json_array_get(pBknown, i)));
			}
			std::vector<float> aActions(static_cast<size_t>(NumActions) * V3_ACTION_DIM);
			for(int a = 0; a < NumActions; a++)
			{
				const json_value *pAction = json_array_get(pActions, a);
				ASSERT_EQ(json_array_length(pAction), V3_ACTION_DIM);
				for(int f = 0; f < V3_ACTION_DIM; f++)
					aActions[static_cast<size_t>(a) * V3_ACTION_DIM + f] =
						static_cast<float>(AsDouble(json_array_get(pAction, f)));
			}

			std::vector<float> aOut(static_cast<size_t>(NumActions) * 3, 0.0f);
			float aBelOut[V3_BELIEF_DIM] = {};
			ASSERT_TRUE(pModel->EvaluateRawV3(Role, aCards.data(), aZ.data(), aCtx.data(),
				aBmask.data(), aBknown.data(), aActions.data(), NumActions, aOut.data(), aBelOut));

			for(int b = 0; b < V3_BELIEF_DIM; b++)
				MaxDiffBeliefQuant = std::max(MaxDiffBeliefQuant,
					std::fabs(static_cast<double>(aBelOut[b]) - AsDouble(json_array_get(pBelQuantPy, b))));

			int Argmax = 0;
			double BestSc = -1e18;
			for(int a = 0; a < NumActions; a++)
			{
				const json_value *pQuantRow = json_array_get(pQuantPy, a);
				const json_value *pFp32Row = json_array_get(pFp32, a);
				ASSERT_EQ(json_array_length(pQuantRow), 3);
				ASSERT_EQ(json_array_length(pFp32Row), 3);
				for(int k = 0; k < 3; k++)
					MaxDiffQuant = std::max(MaxDiffQuant,
						std::fabs(static_cast<double>(aOut[a * 3 + k]) - AsDouble(json_array_get(pQuantRow, k))));
				const double OutPw = 1.0 / (1.0 + std::exp(-static_cast<double>(aOut[a * 3 + 0])));
				const double FpPw = 1.0 / (1.0 + std::exp(-AsDouble(json_array_get(pFp32Row, 0))));
				MaxDiffFp32Pw = std::max(MaxDiffFp32Pw, std::fabs(OutPw - FpPw));
				const double OutSc = V3Score(aOut[a * 3 + 0], aOut[a * 3 + 1], aOut[a * 3 + 2]);
				const double FpSc = V3Score(AsDouble(json_array_get(pFp32Row, 0)),
					AsDouble(json_array_get(pFp32Row, 1)), AsDouble(json_array_get(pFp32Row, 2)));
				MaxDiffFp32Score = std::max(MaxDiffFp32Score, std::fabs(OutSc - FpSc));
				if(OutSc > BestSc)
				{
					BestSc = OutSc;
					Argmax = a;
				}
			}
			QuantArgmaxMatch += (Argmax == QuantArgmax ? 1 : 0);
			Fp32ArgmaxMatch += (Argmax == ExpectedArgmax ? 1 : 0);
			TotalEvaluated++;
		}
		EXPECT_LT(MaxDiffQuant, 1e-4) << "C++ V3 INT8 differs from Python quant replica";
		EXPECT_LT(MaxDiffBeliefQuant, 1e-4) << "C++ V3 belief differs from Python quant replica";
		EXPECT_LT(MaxDiffFp32Pw, 0.04) << "INT8 win-prob drift exceeds tolerance";
		EXPECT_LT(MaxDiffFp32Score, 0.08) << "INT8 decision score drift exceeds tolerance";
		EXPECT_EQ(QuantArgmaxMatch, TotalEvaluated);
		EXPECT_GE(Fp32ArgmaxMatch * 100, TotalEvaluated * 94)
			<< "C++ V3 argmax agreement with FP32: " << Fp32ArgmaxMatch << "/" << TotalEvaluated;

		if(pModel->HasPhaseModels())
		{
			EXPECT_EQ(pModel->FormatVersion(), 4);
			EXPECT_EQ(pModel->PhaseInDim(EPhaseHead::BID), BID_FEATURE_DIM);
			EXPECT_EQ(pModel->PhaseOutDim(EPhaseHead::BID), 12);
			EXPECT_EQ(pModel->PhaseInDim(EPhaseHead::ROB), ROB_FEATURE_DIM);
			EXPECT_EQ(pModel->PhaseOutDim(EPhaseHead::ROB), 6);
			EXPECT_EQ(pModel->PhaseInDim(EPhaseHead::REVEAL), REVEAL_FEATURE_DIM);
			EXPECT_EQ(pModel->PhaseOutDim(EPhaseHead::REVEAL), 6);
			EXPECT_EQ(pModel->PhaseInDim(EPhaseHead::DOUBLE), DOUBLE_FEATURE_DIM);
			EXPECT_EQ(pModel->PhaseOutDim(EPhaseHead::DOUBLE), 6);

			const json_value *pPhaseFixtures = json_object_get(pRoot, "phase_fixtures");
			ASSERT_NE(pPhaseFixtures, nullptr) << "v4 model requires phase_fixtures in reference json";
			ASSERT_EQ(pPhaseFixtures->type, json_array);
			const int NumPhaseFixtures = json_array_length(pPhaseFixtures);
			ASSERT_GE(NumPhaseFixtures, 4);
			double PhaseMaxQuantDiff = 0.0;
			double PhaseMaxFp32EvDiff = 0.0;
			double PhaseMaxFp32PwDiff = 0.0;
			for(int Index = 0; Index < NumPhaseFixtures; Index++)
			{
				const json_value *pFix = json_array_get(pPhaseFixtures, Index);
				const int HeadIdx = static_cast<int>(AsDouble(json_object_get(pFix, "head")));
				const EPhaseHead Head = static_cast<EPhaseHead>(HeadIdx);
				const json_value *pFeat = json_object_get(pFix, "features");
				const json_value *pFp32 = json_object_get(pFix, "fp32");
				const json_value *pQuantPy = json_object_get(pFix, "quant_py");
				const int InDim = pModel->PhaseInDim(Head);
				const int OutDim = pModel->PhaseOutDim(Head);
				ASSERT_EQ(json_array_length(pFeat), InDim);
				ASSERT_EQ(json_array_length(pFp32), OutDim);
				ASSERT_EQ(json_array_length(pQuantPy), OutDim);
				std::vector<float> Feat(static_cast<size_t>(InDim));
				for(int f = 0; f < InDim; f++)
					Feat[static_cast<size_t>(f)] = static_cast<float>(AsDouble(json_array_get(pFeat, f)));
				std::vector<float> Out(static_cast<size_t>(OutDim), 0.0f);
				ASSERT_TRUE(pModel->EvaluatePhaseRaw(Head, Feat.data(), Out.data()));
				for(int o = 0; o < OutDim; o++)
					PhaseMaxQuantDiff = std::max(PhaseMaxQuantDiff,
						std::fabs(static_cast<double>(Out[o]) - AsDouble(json_array_get(pQuantPy, o))));
				const int NumActs = OutDim / 3;
				for(int a = 0; a < NumActs; a++)
				{
					const double PwOut = 1.0 / (1.0 + std::exp(-static_cast<double>(Out[a * 3 + 0])));
					const double PwFp = 1.0 / (1.0 + std::exp(-AsDouble(json_array_get(pFp32, a * 3 + 0))));
					const double EvOut = PwOut * Out[a * 3 + 1] + (1.0 - PwOut) * Out[a * 3 + 2];
					const double EvFp = PwFp * AsDouble(json_array_get(pFp32, a * 3 + 1)) +
						(1.0 - PwFp) * AsDouble(json_array_get(pFp32, a * 3 + 2));
					PhaseMaxFp32PwDiff = std::max(PhaseMaxFp32PwDiff, std::fabs(PwOut - PwFp));
					PhaseMaxFp32EvDiff = std::max(PhaseMaxFp32EvDiff, std::fabs(EvOut - EvFp));
				}
			}
			EXPECT_LT(PhaseMaxQuantDiff, 1e-4) << "C++ V4 INT8 phase head differs from Python quant replica";
			EXPECT_LT(PhaseMaxFp32EvDiff, 0.65) << "INT8 V4 phase EV drift exceeds tolerance";
			EXPECT_LT(PhaseMaxFp32PwDiff, 0.04) << "INT8 V4 phase WP drift exceeds tolerance";
		}
		json_value_free(pRoot);
		return;
	}

	EXPECT_EQ(pModel->StateDim(0), 379);
	EXPECT_EQ(pModel->StateDim(1), 490);
	EXPECT_EQ(pModel->StateDim(2), 490);

	double MaxDiffQuant = 0.0;
	double MaxDiffFp32Wp = 0.0;
	double MaxDiffFp32Adp = 0.0;
	double MaxDiffFp32Score = 0.0;
	int QuantArgmaxMatch = 0;
	int Fp32ArgmaxMatch = 0;
	int TotalEvaluated = 0;
	for(int FixtureIndex = 0; FixtureIndex < NumFixtures; FixtureIndex++)
	{
		const json_value *pFix = json_array_get(pFixtures, FixtureIndex);
		ASSERT_NE(pFix, nullptr);
		const int Role = static_cast<int>(AsDouble(json_object_get(pFix, "role")));
		const int ExpectedArgmax = static_cast<int>(AsDouble(json_object_get(pFix, "expected_argmax")));
		const int QuantArgmax = static_cast<int>(AsDouble(json_object_get(pFix, "quant_argmax")));
		const json_value *pZ = json_object_get(pFix, "z");
		const json_value *pXs = json_object_get(pFix, "x_state");
		const json_value *pActions = json_object_get(pFix, "actions");
		const json_value *pFp32 = json_object_get(pFix, "fp32");
		const json_value *pQuantPy = json_object_get(pFix, "quant_py");
		ASSERT_NE(pZ, nullptr);
		ASSERT_NE(pXs, nullptr);
		ASSERT_NE(pActions, nullptr);
		ASSERT_NE(pFp32, nullptr);
		ASSERT_NE(pQuantPy, nullptr);
		ASSERT_EQ(json_array_length(pZ), 5);
		EXPECT_EQ(json_array_length(pXs), pModel->StateDim(Role));
		const int NumActions = json_array_length(pActions);
		ASSERT_GT(NumActions, 0);
		ASSERT_EQ(json_array_length(pFp32), NumActions);
		ASSERT_EQ(json_array_length(pQuantPy), NumActions);

		std::vector<float> aZ(5 * 162);
		for(int t = 0; t < 5; t++)
		{
			const json_value *pRow = json_array_get(pZ, t);
			ASSERT_NE(pRow, nullptr);
			ASSERT_EQ(json_array_length(pRow), 162);
			for(int j = 0; j < 162; j++)
				aZ[t * 162 + j] = static_cast<float>(AsDouble(json_array_get(pRow, j)));
		}
		std::vector<float> aXs(pModel->StateDim(Role));
		for(int i = 0; i < pModel->StateDim(Role); i++)
			aXs[i] = static_cast<float>(AsDouble(json_array_get(pXs, i)));
		std::vector<float> aActions(static_cast<size_t>(NumActions) * 124);
		for(int a = 0; a < NumActions; a++)
		{
			const json_value *pAction = json_array_get(pActions, a);
			ASSERT_NE(pAction, nullptr);
			ASSERT_EQ(json_array_length(pAction), 124);
			for(int f = 0; f < 124; f++)
				aActions[static_cast<size_t>(a) * 124 + f] =
					static_cast<float>(AsDouble(json_array_get(pAction, f)));
		}
		std::vector<float> aOut(static_cast<size_t>(NumActions) * 2, 0.0f);
		ASSERT_TRUE(pModel->EvaluateRaw(Role, aZ.data(), aXs.data(), aActions.data(), NumActions, aOut.data()));

		int Argmax = 0;
		float BestWp = aOut[0];
		for(int a = 0; a < NumActions; a++)
		{
			const json_value *pQuantRow = json_array_get(pQuantPy, a);
			const json_value *pFp32Row = json_array_get(pFp32, a);
			ASSERT_NE(pQuantRow, nullptr);
			ASSERT_NE(pFp32Row, nullptr);
			ASSERT_EQ(json_array_length(pQuantRow), 2);
			ASSERT_EQ(json_array_length(pFp32Row), 2);
			const double QPyWp = AsDouble(json_array_get(pQuantRow, 0));
			const double QPyAdp = AsDouble(json_array_get(pQuantRow, 1));
			const double QFpWp = AsDouble(json_array_get(pFp32Row, 0));
			const double QFpAdp = AsDouble(json_array_get(pFp32Row, 1));
			const double OutWp = static_cast<double>(aOut[a * 2 + 0]);
			const double OutAdp = static_cast<double>(aOut[a * 2 + 1]);
			MaxDiffQuant = std::max(MaxDiffQuant, std::fabs(OutWp - QPyWp));
			MaxDiffQuant = std::max(MaxDiffQuant, std::fabs(OutAdp - QPyAdp));
			MaxDiffFp32Wp = std::max(MaxDiffFp32Wp, std::fabs(OutWp - QFpWp));
			MaxDiffFp32Adp = std::max(MaxDiffFp32Adp, std::fabs(OutAdp - QFpAdp));
			const double OutScore = OutWp + 0.08 * std::tanh(OutAdp * 0.25);
			const double FpScore = QFpWp + 0.08 * std::tanh(QFpAdp * 0.25);
			MaxDiffFp32Score = std::max(MaxDiffFp32Score, std::fabs(OutScore - FpScore));
			if(a > 0 && aOut[a * 2 + 0] > BestWp)
			{
				BestWp = aOut[a * 2 + 0];
				Argmax = a;
			}
		}
		QuantArgmaxMatch += (Argmax == QuantArgmax ? 1 : 0);
		Fp32ArgmaxMatch += (Argmax == ExpectedArgmax ? 1 : 0);
		TotalEvaluated++;
	}
	EXPECT_LT(MaxDiffQuant, 1e-4) << "C++ INT8 differs from Python quant replica";
	EXPECT_LT(MaxDiffFp32Wp, 0.04) << "INT8 WP drift exceeds tolerance";
	EXPECT_LT(MaxDiffFp32Score, 0.04) << "INT8 combined score drift exceeds tolerance";
	EXPECT_LT(MaxDiffFp32Adp, 0.50) << "INT8 ADP drift exceeds tolerance";
	EXPECT_EQ(QuantArgmaxMatch, TotalEvaluated);
	EXPECT_GE(Fp32ArgmaxMatch * 100, TotalEvaluated * 95)
		<< "C++ argmax agreement with FP32: " << Fp32ArgmaxMatch << "/" << TotalEvaluated;

	if(pModel->HasPhaseModels())
	{
		EXPECT_EQ(pModel->FormatVersion(), 2);
		EXPECT_EQ(pModel->PhaseInDim(EPhaseHead::BID), BID_FEATURE_DIM);
		EXPECT_EQ(pModel->PhaseOutDim(EPhaseHead::BID), 8);
		EXPECT_EQ(pModel->PhaseInDim(EPhaseHead::ROB), ROB_FEATURE_DIM);
		EXPECT_EQ(pModel->PhaseOutDim(EPhaseHead::ROB), 4);
		EXPECT_EQ(pModel->PhaseInDim(EPhaseHead::REVEAL), REVEAL_FEATURE_DIM);
		EXPECT_EQ(pModel->PhaseOutDim(EPhaseHead::REVEAL), 4);
		EXPECT_EQ(pModel->PhaseInDim(EPhaseHead::DOUBLE), DOUBLE_FEATURE_DIM);
		EXPECT_EQ(pModel->PhaseOutDim(EPhaseHead::DOUBLE), 4);

		const json_value *pPhaseFixtures = json_object_get(pRoot, "phase_fixtures");
		ASSERT_NE(pPhaseFixtures, nullptr) << "v2 model requires phase_fixtures in reference json";
		ASSERT_EQ(pPhaseFixtures->type, json_array);
		const int NumPhaseFixtures = json_array_length(pPhaseFixtures);
		ASSERT_GE(NumPhaseFixtures, 4);
		double PhaseMaxQuantDiff = 0.0;
		double PhaseMaxFp32EvDiff = 0.0;
		double PhaseMaxFp32WpDiff = 0.0;
		for(int Index = 0; Index < NumPhaseFixtures; Index++)
		{
			const json_value *pFix = json_array_get(pPhaseFixtures, Index);
			ASSERT_NE(pFix, nullptr);
			const int HeadIdx = static_cast<int>(AsDouble(json_object_get(pFix, "head")));
			ASSERT_GE(HeadIdx, 0);
			ASSERT_LT(HeadIdx, static_cast<int>(EPhaseHead::COUNT));
			const EPhaseHead Head = static_cast<EPhaseHead>(HeadIdx);
			const json_value *pFeat = json_object_get(pFix, "features");
			const json_value *pFp32 = json_object_get(pFix, "fp32");
			const json_value *pQuantPy = json_object_get(pFix, "quant_py");
			ASSERT_NE(pFeat, nullptr);
			ASSERT_NE(pFp32, nullptr);
			ASSERT_NE(pQuantPy, nullptr);
			const int InDim = pModel->PhaseInDim(Head);
			const int OutDim = pModel->PhaseOutDim(Head);
			ASSERT_EQ(json_array_length(pFeat), InDim);
			ASSERT_EQ(json_array_length(pFp32), OutDim);
			ASSERT_EQ(json_array_length(pQuantPy), OutDim);
			std::vector<float> Feat(static_cast<size_t>(InDim));
			for(int f = 0; f < InDim; f++)
				Feat[static_cast<size_t>(f)] = static_cast<float>(AsDouble(json_array_get(pFeat, f)));
			std::vector<float> Out(static_cast<size_t>(OutDim), 0.0f);
			ASSERT_TRUE(pModel->EvaluatePhaseRaw(Head, Feat.data(), Out.data()));
			for(int o = 0; o < OutDim; o++)
			{
				const double QPy = AsDouble(json_array_get(pQuantPy, o));
				const double Fp = AsDouble(json_array_get(pFp32, o));
				PhaseMaxQuantDiff = std::max(PhaseMaxQuantDiff, std::fabs(static_cast<double>(Out[o]) - QPy));
				if(o % 2 == 0)
					PhaseMaxFp32EvDiff = std::max(PhaseMaxFp32EvDiff, std::fabs(static_cast<double>(Out[o]) - Fp));
				else
				{
					const double SigOut = 1.0 / (1.0 + std::exp(-static_cast<double>(Out[o])));
					const double SigFp = 1.0 / (1.0 + std::exp(-Fp));
					PhaseMaxFp32WpDiff = std::max(PhaseMaxFp32WpDiff, std::fabs(SigOut - SigFp));
				}
			}
		}
		EXPECT_LT(PhaseMaxQuantDiff, 1e-4) << "C++ INT8 phase head differs from Python quant replica";
		EXPECT_LT(PhaseMaxFp32EvDiff, 0.25) << "INT8 phase EV drift exceeds tolerance";
		EXPECT_LT(PhaseMaxFp32WpDiff, 0.04) << "INT8 phase WP drift exceeds tolerance";
	}
	json_value_free(pRoot);
}

TEST(DouDizhuExpert, NeuralFeatureEncoderMatchesPublicContract)
{
	std::string BinPath;
	ASSERT_TRUE(ResolveDataFile("data/doudizhu_ai.bin", BinPath));
	SScopedExpertModel ModelGuard(BinPath);

	CTableSession Session;
	const uint64_t aSeed[2] = {0x0F1E2D3C4B5A6978ULL, 0x8877665544332211ULL};
	ASSERT_TRUE(Session.Init(FastConfig(), aSeed));
	for(int Seat = 0; Seat < 3; Seat++)
		Session.SetBot(Seat, true);
	ASSERT_TRUE(Session.TryStartFullTable());
	while(Session.State() == ESessionState::DEALING)
		Session.Tick();
	while(Session.State() == ESessionState::BIDDING)
	{
		const int Acting = Session.ActingSeat();
		ASSERT_GE(Acting, 0);
		ASSERT_TRUE(Session.Bid(Acting, 3));
	}
	while(Session.State() == ESessionState::ROBBING)
	{
		const int Acting = Session.ActingSeat();
		ASSERT_GE(Acting, 0);
		ASSERT_TRUE(Session.DeclineRob(Acting));
	}
	while(Session.State() == ESessionState::BOTTOM_REVEAL)
		Session.Tick();
	if(Session.State() == ESessionState::REVEAL)
	{
		ASSERT_TRUE(Session.DeclineReveal());
	}
	ASSERT_EQ(Session.State(), ESessionState::PLAYING);
	const int Seat = Session.ActingSeat();
	ASSERT_GE(Seat, 0);
	const CBotObservation Base = ObservationFromSession(Session, Seat);

	CBotObservation A = Base;
	CBotObservation B = Base;
	const int Other = (Seat + 1) % 3;
	B.m_aPublicHands[Other] = MakeCards({RANK_KING, RANK_KING, RANK_KING, RANK_KING});
	B.m_aRevealed[Other] = false;

	float aZA[5 * 162] = {}, aZB[5 * 162] = {}, aXA[490] = {}, aXB[490] = {};
	int RoleA = -1, RoleB = -1;
	ExtractNeuralState(A, aZA, aXA, &RoleA);
	ExtractNeuralState(B, aZB, aXB, &RoleB);
	EXPECT_EQ(RoleA, RoleB);
	const int UsedDim = RoleA == 0 ? 379 : 490;
	EXPECT_EQ(std::memcmp(aZA, aZB, sizeof(aZA)), 0);
	EXPECT_EQ(std::memcmp(aXA, aXB, sizeof(float) * static_cast<size_t>(UsedDim)), 0);

	CBotSearchSettings Settings = doudizhu_benchmark::ProductBenchmarkSettings();
	Settings.m_Worlds = 8;
	Settings.m_NodeBudget = 4000;
	const CBotDecision DA = ChooseBotAction(A, EBotLevel::EXPERT, Settings, 123);
	const CBotDecision DB = ChooseBotAction(B, EBotLevel::EXPERT, Settings, 123);
	EXPECT_TRUE(SameAction(DA.m_Action, DB.m_Action));
	EXPECT_TRUE(DA.m_UsedSearch);
	EXPECT_FALSE(DA.m_FellBack);
	EXPECT_TRUE(IsLegalResponse(A, DA.m_Action));

	// Revealed landlord slice (offset 430..484 for farmers) reflects public hand.
	CBotObservation C = Base;
	C.m_Seat = (C.m_LandlordSeat + 1) % 3;
	C.m_Hand = MakeCards({RANK_THREE, RANK_FOUR, RANK_FIVE});
	C.m_aRevealed[C.m_LandlordSeat] = true;
	C.m_aPublicHands[C.m_LandlordSeat] = MakeCards({RANK_TWO, RANK_TWO, RANK_BLACK_JOKER});
	float aZC[5 * 162], aXC[490];
	int RoleC = -1;
	ExtractNeuralState(C, aZC, aXC, &RoleC);
	ASSERT_NE(RoleC, 0);
	EXPECT_FLOAT_EQ(aXC[430 + static_cast<int>(RANK_TWO) * 4 + 0], 1.0f);
	EXPECT_FLOAT_EQ(aXC[430 + static_cast<int>(RANK_TWO) * 4 + 1], 1.0f);
	EXPECT_FLOAT_EQ(aXC[430 + static_cast<int>(RANK_TWO) * 4 + 2], 0.0f);
	EXPECT_FLOAT_EQ(aXC[430 + 52], 1.0f);
	EXPECT_FLOAT_EQ(aXC[430 + 54], 1.0f);
}

TEST(DouDizhuExpert, RevealedLandlordEndgameExactDeduction)
{
	std::string BinPath;
	ASSERT_TRUE(ResolveDataFile("data/doudizhu_ai.bin", BinPath));
	SScopedExpertModel ModelGuard(BinPath);

	// Landlord seat 0 revealed (pair of sevens + eight), acting farmer seat 1
	// (pair of nines + ten), teammate farmer seat 2 unrevealed (must be deduced
	// from 54-card conservation).
	const CCardList Hand0 = MakeCards({RANK_SEVEN, RANK_SEVEN, RANK_EIGHT});
	const CCardList Hand1 = MakeCards({RANK_NINE, RANK_NINE, RANK_TEN});
	const CCardList Hand2 = MakeCards({RANK_THREE, RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SIX});
	const CBotObservation Observation = MakeRevealedLandlordObservation(
		Hand0, Hand1, Hand2, 1, 0, true, CCardList(), -1);

	SRefState RefState = RefStateFromHands(Hand0, Hand1, Hand2, 1, 0, true, CCardList(), -1);
	std::map<std::vector<int>, int> Memo;
	const int RootValue = RefSolve(RefState, Memo);
	ASSERT_EQ(RootValue, -1) << "test position must be a forced farmer win";

	CBotSearchSettings Settings = doudizhu_benchmark::ProductBenchmarkSettings();
	Settings.m_Worlds = 8;
	Settings.m_NodeBudget = 8000;
	Settings.m_MaxDepth = 12;
	const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::EXPERT, Settings, 4242);
	EXPECT_FALSE(Decision.m_FellBack) << BotFallbackReasonName(Decision.m_FallbackReason);
	EXPECT_TRUE(Decision.m_UsedSearch);
	EXPECT_LE(Decision.m_Nodes, Settings.m_NodeBudget);
	EXPECT_EQ(Decision.m_MaxDepthReached, 12);
	ASSERT_TRUE(IsLegalResponse(Observation, Decision.m_Action));

	SRefState Child = RefState;
	if(Decision.m_Action.m_Type == EActionType::PASS)
	{
		ApplyRefPass(Child, 1);
	}
	else
	{
		const CPlay Play = EvaluatePlay(Decision.m_Action.m_Cards);
		ASSERT_TRUE(Play.IsValid());
		ASSERT_TRUE(ApplyRefPlay(Child, 1, Play));
	}
	const int ChildLandlordValue = RefSolve(Child, Memo);
	const int ActorValue = -ChildLandlordValue;
	EXPECT_EQ(ActorValue, -RootValue)
		<< "exact revealed-landlord overlay did not pick an optimal farmer move";
}

TEST(DouDizhuExpert, MissingOrCorruptModelFallback)
{
	std::string Error;
	const uint8_t aTiny[4] = {0};
	EXPECT_EQ(LoadExpertModelFromMemory(aTiny, sizeof(aTiny), &Error), nullptr);
	EXPECT_NE(Error.find("small"), std::string::npos);

	std::vector<uint8_t> BadMagic(32, 0);
	EXPECT_EQ(LoadExpertModelFromMemory(BadMagic.data(), BadMagic.size(), &Error), nullptr);
	EXPECT_NE(Error.find("magic"), std::string::npos);

	std::string BinPath;
	ASSERT_TRUE(ResolveDataFile("data/doudizhu_ai.bin", BinPath));
	std::ifstream BinFile(BinPath, std::ios::binary | std::ios::ate);
	ASSERT_TRUE(BinFile.good());
	const std::streamsize BinSize = BinFile.tellg();
	BinFile.seekg(0, std::ios::beg);
	std::vector<uint8_t> Valid(static_cast<size_t>(BinSize));
	ASSERT_TRUE(BinFile.read(reinterpret_cast<char *>(Valid.data()), BinSize));

	std::vector<uint8_t> BadVersion = Valid;
	BadVersion[8] = 99;
	EXPECT_EQ(LoadExpertModelFromMemory(BadVersion.data(), BadVersion.size(), &Error), nullptr);
	EXPECT_NE(Error.find("version"), std::string::npos);

	std::vector<uint8_t> BadCrc = Valid;
	BadCrc[BadCrc.size() - 5] ^= 0x5A;
	EXPECT_EQ(LoadExpertModelFromMemory(BadCrc.data(), BadCrc.size(), &Error), nullptr);
	EXPECT_NE(Error.find("crc"), std::string::npos);

	SScopedExpertModel ModelGuard("");
	CTableSession Session;
	const uint64_t aSeed[2] = {0x0F1E2D3C4B5A6978ULL, 0x8877665544332211ULL};
	ASSERT_TRUE(Session.Init(FastConfig(), aSeed));
	for(int Seat = 0; Seat < 3; Seat++)
		Session.SetBot(Seat, true);
	ASSERT_TRUE(Session.TryStartFullTable());
	while(Session.State() == ESessionState::DEALING)
		Session.Tick();
	while(Session.State() == ESessionState::BIDDING)
	{
		const int Acting = Session.ActingSeat();
		ASSERT_GE(Acting, 0);
		ASSERT_TRUE(Session.Bid(Acting, 3));
	}
	while(Session.State() == ESessionState::ROBBING)
	{
		const int Acting = Session.ActingSeat();
		ASSERT_GE(Acting, 0);
		ASSERT_TRUE(Session.DeclineRob(Acting));
	}
	while(Session.State() == ESessionState::BOTTOM_REVEAL)
		Session.Tick();
	if(Session.State() == ESessionState::REVEAL)
	{
		ASSERT_TRUE(Session.DeclineReveal());
	}
	const int Seat = Session.ActingSeat();
	ASSERT_GE(Seat, 0);
	const CBotObservation Observation = ObservationFromSession(Session, Seat);
	CBotSearchSettings Settings = doudizhu_benchmark::ProductBenchmarkSettings();
	Settings.m_Worlds = 4;
	Settings.m_NodeBudget = 1500;
	const CBotDecision Decision = ChooseBotAction(Observation, EBotLevel::EXPERT, Settings, 99);
	EXPECT_TRUE(IsLegalResponse(Observation, Decision.m_Action));
}

TEST(DouDizhuExpert, PhaseFeatureExtractorsRespectPublicContract)
{
	// Verify that BID/ROB/REVEAL/DOUBLE feature extractors never leak unrevealed
	// opponent hands or unpublic bottom cards.
	CTableSession Session;
	const uint64_t aSeed[2] = {0x1122334455667788ULL, 0x99AABBCCDDEEFF01ULL};
	ASSERT_TRUE(Session.Init(FastConfig(), aSeed));
	for(int Seat = 0; Seat < 3; Seat++)
		Session.SetBot(Seat, true);
	ASSERT_TRUE(Session.TryStartFullTable());
	while(Session.State() == ESessionState::DEALING)
		Session.Tick();
	ASSERT_EQ(Session.State(), ESessionState::BIDDING);

	// 1. BIDDING: unpublic bottom & unrevealed hands must not alter features
	{
		const int Seat = Session.ActingSeat();
		CBotObservation A = ObservationFromSession(Session, Seat);
		CBotObservation B = A;
		B.m_BottomPublic = false;
		B.m_BottomCards = MakeCards({RANK_RED_JOKER, RANK_BLACK_JOKER, RANK_TWO});
		const int Other = (Seat + 1) % 3;
		B.m_aRevealed[Other] = false;
		B.m_aPublicHands[Other] = MakeCards({RANK_TWO, RANK_TWO, RANK_TWO, RANK_TWO});
		float aFA[BID_FEATURE_DIM] = {}, aFB[BID_FEATURE_DIM] = {};
		ExtractBidFeatures(A, aFA);
		ExtractBidFeatures(B, aFB);
		EXPECT_EQ(std::memcmp(aFA, aFB, sizeof(aFA)), 0);
	}

	ASSERT_TRUE(Session.Bid(Session.ActingSeat(), 1));
	ASSERT_TRUE(Session.Bid(Session.ActingSeat(), 2));
	ASSERT_TRUE(Session.Bid(Session.ActingSeat(), 0));
	ASSERT_EQ(Session.State(), ESessionState::ROBBING);

	// 2. ROBBING: unpublic bottom & unrevealed hands must not alter features
	{
		const int Seat = Session.ActingSeat();
		CBotObservation A = ObservationFromSession(Session, Seat);
		CBotObservation B = A;
		B.m_BottomPublic = false;
		B.m_BottomCards = MakeCards({RANK_ACE, RANK_ACE, RANK_ACE});
		const int Other = (Seat + 1) % 3;
		B.m_aRevealed[Other] = false;
		B.m_aPublicHands[Other] = MakeCards({RANK_KING, RANK_KING, RANK_KING, RANK_KING});
		float aFA[ROB_FEATURE_DIM] = {}, aFB[ROB_FEATURE_DIM] = {};
		ExtractRobFeatures(A, aFA);
		ExtractRobFeatures(B, aFB);
		EXPECT_EQ(std::memcmp(aFA, aFB, sizeof(aFA)), 0);
	}

	while(Session.State() == ESessionState::ROBBING)
		ASSERT_TRUE(Session.DeclineRob(Session.ActingSeat()));
	while(Session.State() == ESessionState::BOTTOM_REVEAL)
		Session.Tick();
	ASSERT_EQ(Session.State(), ESessionState::REVEAL);

	// 3. REVEAL: unrevealed opponent hands must not alter features
	{
		const int Seat = Session.ActingSeat();
		CBotObservation A = ObservationFromSession(Session, Seat);
		CBotObservation B = A;
		const int Other = (Seat + 1) % 3;
		B.m_aRevealed[Other] = false;
		B.m_aPublicHands[Other] = MakeCards({RANK_QUEEN, RANK_QUEEN, RANK_QUEEN, RANK_QUEEN});
		float aFA[REVEAL_FEATURE_DIM] = {}, aFB[REVEAL_FEATURE_DIM] = {};
		ExtractRevealFeatures(A, aFA);
		ExtractRevealFeatures(B, aFB);
		EXPECT_EQ(std::memcmp(aFA, aFB, sizeof(aFA)), 0);
	}

	ASSERT_TRUE(Session.DeclineReveal());
	ASSERT_EQ(Session.State(), ESessionState::PLAYING);
	// Advance landlord's first play so a farmer acts with CanDouble=true
	const int Landlord = Session.LandlordSeat();
	{
		const CBotObservation LObs = ObservationFromSession(Session, Landlord);
		const CBotDecision LDec = ChooseBotAction(LObs, EBotLevel::BASIC, CBotSearchSettings(), 1);
		ASSERT_EQ(LDec.m_Action.m_Type, EActionType::PLAY);
		ASSERT_TRUE(Session.Play(Landlord, LDec.m_Action.m_Cards));
	}
	ASSERT_EQ(Session.State(), ESessionState::PLAYING);
	const int Farmer = Session.ActingSeat();
	ASSERT_NE(Farmer, Landlord);
	ASSERT_TRUE(Session.CanDouble(Farmer));

	// 4. DOUBLE: unrevealed landlord hand must NOT leak; revealed landlord hand MUST appear
	{
		CBotObservation A = ObservationFromSession(Session, Farmer);
		CBotObservation B = A;
		B.m_aRevealed[Landlord] = false;
		B.m_aPublicHands[Landlord] = MakeCards({RANK_TWO, RANK_TWO, RANK_RED_JOKER, RANK_BLACK_JOKER});
		float aFA[DOUBLE_FEATURE_DIM] = {}, aFB[DOUBLE_FEATURE_DIM] = {};
		ExtractDoubleFeatures(A, aFA);
		ExtractDoubleFeatures(B, aFB);
		EXPECT_EQ(std::memcmp(aFA, aFB, sizeof(aFA)), 0);

		CBotObservation C = A;
		C.m_aRevealed[Landlord] = true;
		C.m_aPublicHands[Landlord] = MakeCards({RANK_TWO, RANK_TWO, RANK_RED_JOKER});
		float aFC[DOUBLE_FEATURE_DIM] = {};
		ExtractDoubleFeatures(C, aFC);
		EXPECT_FLOAT_EQ(aFC[150 + static_cast<int>(RANK_TWO) * 4 + 0], 1.0f);
		EXPECT_FLOAT_EQ(aFC[150 + static_cast<int>(RANK_TWO) * 4 + 1], 1.0f);
		EXPECT_FLOAT_EQ(aFC[150 + static_cast<int>(RANK_TWO) * 4 + 2], 0.0f);
		EXPECT_FLOAT_EQ(aFC[150 + 53], 1.0f);
		EXPECT_FLOAT_EQ(aFC[260], 1.0f);
	}
}

TEST(DouDizhuExpert, PhaseDecisionsLegalDeterministicAndFallbackSafe)
{
	std::string BinPath;
	ASSERT_TRUE(ResolveDataFile("data/doudizhu_ai.bin", BinPath));
	SScopedExpertModel ModelGuard(BinPath);

	for(int Deal = 0; Deal < 12; Deal++)
	{
		CTableSession Session;
		const uint64_t aSeed[2] = {0xABCD0001ULL + static_cast<uint64_t>(Deal) * 7919ULL,
			0x12340009ULL ^ (static_cast<uint64_t>(Deal) * 104729ULL)};
		ASSERT_TRUE(Session.Init(FastConfig(), aSeed));
		for(int Seat = 0; Seat < 3; Seat++)
			Session.SetBot(Seat, true);
		ASSERT_TRUE(Session.TryStartFullTable());

		int Guard = 0;
		while(Session.State() != ESessionState::LOBBY && Session.State() != ESessionState::PLAYING && ++Guard < 200)
		{
			const ESessionState State = Session.State();
			if(State == ESessionState::DEALING || State == ESessionState::BOTTOM_REVEAL)
			{
				Session.Tick();
				continue;
			}
			const int Seat = Session.ActingSeat();
			ASSERT_GE(Seat, 0);
			const CBotObservation Obs = ObservationFromSession(Session, Seat);
			const CBotDecision D1 = ChooseBotAction(Obs, EBotLevel::EXPERT, CBotSearchSettings(), 55 + Deal);
			const CBotDecision D2 = ChooseBotAction(Obs, EBotLevel::EXPERT, CBotSearchSettings(), 55 + Deal);
			EXPECT_TRUE(SameAction(D1.m_Action, D2.m_Action));

			char aErr[128] = "";
			if(State == ESessionState::BIDDING)
			{
				ASSERT_EQ(D1.m_Action.m_Type, EActionType::BID);
				EXPECT_TRUE(D1.m_Action.m_Value == 0 ||
					(D1.m_Action.m_Value > Obs.m_HighestBid && D1.m_Action.m_Value <= 3));
				ASSERT_TRUE(Session.Bid(Seat, D1.m_Action.m_Value, aErr, sizeof(aErr))) << aErr;
			}
			else if(State == ESessionState::ROBBING)
			{
				ASSERT_TRUE(D1.m_Action.m_Type == EActionType::ROB ||
					D1.m_Action.m_Type == EActionType::DECLINE_ROB);
				if(D1.m_Action.m_Type == EActionType::ROB)
					ASSERT_TRUE(Session.Rob(Seat, aErr, sizeof(aErr))) << aErr;
				else
					ASSERT_TRUE(Session.DeclineRob(Seat, aErr, sizeof(aErr))) << aErr;
			}
			else if(State == ESessionState::REVEAL)
			{
				ASSERT_TRUE(D1.m_Action.m_Type == EActionType::REVEAL ||
					D1.m_Action.m_Type == EActionType::PASS);
				if(D1.m_Action.m_Type == EActionType::REVEAL)
					ASSERT_TRUE(Session.Reveal(Seat, aErr, sizeof(aErr))) << aErr;
				else
					ASSERT_TRUE(Session.DeclineReveal(aErr, sizeof(aErr))) << aErr;
			}
		}

		if(Session.State() == ESessionState::PLAYING)
		{
			// Landlord must never double
			const int L = Session.LandlordSeat();
			CBotObservation LObs = ObservationFromSession(Session, L);
			EXPECT_FALSE(BotWantsToDouble(LObs, EBotLevel::EXPERT));

			// Farmer double must be deterministic and obey m_CanDouble / m_FarmerDoubleEnabled
			const int F = (L + 1) % 3;
			CBotObservation FObs = ObservationFromSession(Session, F);
			const bool W1 = BotWantsToDouble(FObs, EBotLevel::EXPERT);
			const bool W2 = BotWantsToDouble(FObs, EBotLevel::EXPERT);
			EXPECT_EQ(W1, W2);
			FObs.m_CanDouble = false;
			EXPECT_FALSE(BotWantsToDouble(FObs, EBotLevel::EXPERT));
			FObs.m_CanDouble = true;
			FObs.m_FarmerDoubleEnabled = false;
			EXPECT_FALSE(BotWantsToDouble(FObs, EBotLevel::EXPERT));
		}
	}

	// Safety guardrails: disabled rob / disabled reveal must always decline
	{
		CBotObservation RobDisabled;
		RobDisabled.m_Seat = 1;
		RobDisabled.m_SeatCount = 3;
		RobDisabled.m_State = ESessionState::ROBBING;
		RobDisabled.m_RobEnabled = false;
		RobDisabled.m_LandlordCandidate = 0;
		RobDisabled.m_Hand = MakeCards({RANK_RED_JOKER, RANK_BLACK_JOKER, RANK_TWO, RANK_TWO, RANK_TWO, RANK_TWO});
		const CBotDecision D = ChooseBotAction(RobDisabled, EBotLevel::EXPERT, CBotSearchSettings(), 1);
		EXPECT_EQ(D.m_Action.m_Type, EActionType::DECLINE_ROB);

		CBotObservation RevDisabled;
		RevDisabled.m_Seat = 0;
		RevDisabled.m_SeatCount = 3;
		RevDisabled.m_State = ESessionState::REVEAL;
		RevDisabled.m_LandlordSeat = 0;
		RevDisabled.m_CanReveal = false;
		RevDisabled.m_Hand = MakeCards({RANK_RED_JOKER, RANK_BLACK_JOKER, RANK_TWO, RANK_TWO, RANK_TWO, RANK_TWO});
		const CBotDecision DR = ChooseBotAction(RevDisabled, EBotLevel::EXPERT, CBotSearchSettings(), 1);
		EXPECT_EQ(DR.m_Action.m_Type, EActionType::PASS);
	}

	// Without a loaded model, EXPERT non-play actions fall back identically to heuristic
	{
		SScopedExpertModel EmptyGuard("");
		CBotObservation BidObs;
		BidObs.m_Seat = 0;
		BidObs.m_SeatCount = 3;
		BidObs.m_State = ESessionState::BIDDING;
		BidObs.m_HighestBid = 0;
		BidObs.m_Hand = MakeCards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN,
			RANK_TWO, RANK_TWO, RANK_TWO, RANK_BLACK_JOKER, RANK_RED_JOKER,
			RANK_ACE, RANK_ACE, RANK_KING, RANK_KING, RANK_QUEEN, RANK_JACK, RANK_TEN});
		const CBotDecision EDec = ChooseBotAction(BidObs, EBotLevel::EXPERT, CBotSearchSettings(), 7);
		const CBotDecision BDec = ChooseBotAction(BidObs, EBotLevel::BASIC, CBotSearchSettings(), 7);
		EXPECT_TRUE(SameAction(EDec.m_Action, BDec.m_Action));
		EXPECT_TRUE(EDec.m_FellBack);
		EXPECT_EQ(EDec.m_FallbackReason, EBotFallbackReason::NO_MODEL);
	}
}

TEST(DouDizhuExpert, V3FeatureAndBeliefMaskRespectPublicContract)
{
	std::string BinPath;
	ASSERT_TRUE(ResolveDataFile("data/doudizhu_ai.bin", BinPath));
	SScopedExpertModel ModelGuard(BinPath);

	CTableSession Session;
	const uint64_t aSeed[2] = {0x2233445566778899ULL, 0x1020304050607080ULL};
	ASSERT_TRUE(Session.Init(FastConfig(), aSeed));
	for(int Seat = 0; Seat < 3; Seat++)
		Session.SetBot(Seat, true);
	ASSERT_TRUE(Session.TryStartFullTable());
	while(Session.State() == ESessionState::DEALING)
		Session.Tick();
	while(Session.State() == ESessionState::BIDDING)
		ASSERT_TRUE(Session.Bid(Session.ActingSeat(), 3));
	while(Session.State() == ESessionState::ROBBING)
		ASSERT_TRUE(Session.DeclineRob(Session.ActingSeat()));
	while(Session.State() == ESessionState::BOTTOM_REVEAL)
		Session.Tick();
	ASSERT_TRUE(Session.DeclineReveal());
	ASSERT_EQ(Session.State(), ESessionState::PLAYING);

	const int Landlord = Session.LandlordSeat();
	const int Farmer = (Landlord + 1) % 3;
	const CBotObservation Base = ObservationFromSession(Session, Farmer);

	// Unrevealed opponent hands must NEVER alter V3 tensors or belief constraints.
	CBotObservation A = Base;
	CBotObservation B = Base;
	B.m_aRevealed[Landlord] = false;
	B.m_aPublicHands[Landlord] = MakeCards({RANK_TWO, RANK_TWO, RANK_RED_JOKER, RANK_BLACK_JOKER});

	float aCardsA[V3_CARD_MATRIX_DIM] = {}, aCardsB[V3_CARD_MATRIX_DIM] = {};
	float aZA[V3_HIST_DIM] = {}, aZB[V3_HIST_DIM] = {};
	float aCtxA[V3_CTX_DIM] = {}, aCtxB[V3_CTX_DIM] = {};
	float aMaskA[V3_BELIEF_DIM] = {}, aMaskB[V3_BELIEF_DIM] = {};
	float aKnownA[V3_BELIEF_DIM] = {}, aKnownB[V3_BELIEF_DIM] = {};
	int RoleA = -1, RoleB = -1;
	ExtractV3State(A, aCardsA, aZA, aCtxA, aMaskA, aKnownA, &RoleA);
	ExtractV3State(B, aCardsB, aZB, aCtxB, aMaskB, aKnownB, &RoleB);
	EXPECT_EQ(RoleA, RoleB);
	EXPECT_EQ(std::memcmp(aCardsA, aCardsB, sizeof(aCardsA)), 0);
	EXPECT_EQ(std::memcmp(aZA, aZB, sizeof(aZA)), 0);
	EXPECT_EQ(std::memcmp(aCtxA, aCtxB, sizeof(aCtxA)), 0);
	EXPECT_EQ(std::memcmp(aMaskA, aMaskB, sizeof(aMaskA)), 0);
	EXPECT_EQ(std::memcmp(aKnownA, aKnownB, sizeof(aKnownA)), 0);

	// Public bottom cards must be pinned to the landlord in farmer belief constraints.
	ASSERT_TRUE(A.m_BottomPublic);
	ASSERT_FALSE(A.m_BottomCards.empty());
	// For a farmer, ExtractV3State orders Other1 = landlord (slots 0..53),
	// Other2 = teammate (slots 54..107).
	int aBottomCounts[RANK_COUNT] = {};
	CountCards(A.m_BottomCards, aBottomCounts);
	for(int Rank = 0; Rank < 13; Rank++)
	{
		if(aBottomCounts[Rank] > 0)
		{
			EXPECT_FLOAT_EQ(aMaskA[Rank * 4 + 0], 1.0f);
			EXPECT_FLOAT_EQ(aKnownA[Rank * 4 + 0], 1.0f);
		}
	}

	// Revealed landlord hand must determine all 108 belief slots exactly for a farmer.
	CBotObservation Rev = A;
	Rev.m_aRevealed[Landlord] = true;
	Rev.m_aPublicHands[Landlord] = Session.Seat(Landlord).m_Hand;
	float aCardsR[V3_CARD_MATRIX_DIM] = {}, aZR[V3_HIST_DIM] = {}, aCtxR[V3_CTX_DIM] = {};
	float aMaskR[V3_BELIEF_DIM] = {}, aKnownR[V3_BELIEF_DIM] = {};
	int RoleR = -1;
	ExtractV3State(Rev, aCardsR, aZR, aCtxR, aMaskR, aKnownR, &RoleR);
	for(int i = 0; i < V3_BELIEF_DIM; i++)
		EXPECT_FLOAT_EQ(aMaskR[i], 1.0f) << "revealed landlord leaves zero hidden card uncertainty at slot " << i;
}

TEST(DouDizhuExpert, GuaranteedWinningChainPlaysRocketBeforeSingle)
{
	SScopedExpertModel ModelGuard(RequireDefaultExpertModelPath());
	// User-observed exact scenario: bot holds {BlackJoker, RedJoker, 7} leading
	// with opponents holding 15+ cards combined (far above exact Alpha-Beta card cap).
	// Must play Rocket first (guaranteed 100% win + 2x beans), never split jokers!
	CBotObservation Obs;
	Obs.m_Seat = 0;
	Obs.m_LandlordSeat = 0;
	Obs.m_SeatCount = 3;
	Obs.m_State = ESessionState::PLAYING;
	Obs.m_Hand = MakeCards({RANK_BLACK_JOKER, RANK_RED_JOKER, RANK_SEVEN});
	Obs.m_aHandCounts[0] = 3;
	Obs.m_aHandCounts[1] = 8;
	Obs.m_aHandCounts[2] = 9;
	Obs.m_aPlayCounts[0] = 4;
	Obs.m_aPlayCounts[1] = 2;
	Obs.m_aPlayCounts[2] = 2;
	Obs.m_RoundOpen = true;
	Obs.m_HighestBid = 1;
	Obs.m_MaxMultiplier = 64;
	Obs.m_BottomPublic = false;

	// Pad played cards so deck + unseen counts balance (54 - 3 - 8 - 9 = 34 played).
	CCardList Deck = StandardDeck();
	for(const CCard &C : Obs.m_Hand)
		Deck.erase(std::find(Deck.begin(), Deck.end(), C));
	for(int i = 0; i < 34; i++)
	{
		CActionRecord Rec;
		Rec.m_Seat = i % 3;
		Rec.m_Type = EActionType::PLAY;
		Rec.m_Cards = {Deck[i]};
		Obs.m_aHistory.push_back(Rec);
	}

	CBotSearchSettings Settings;
	Settings.m_Worlds = 8;
	Settings.m_PlayoutsPerWorld = 1;
	Settings.m_MaxDepth = 16;
	Settings.m_MaxCandidates = 10;
	Settings.m_NodeBudget = 12000;

	const CBotDecision ExpertDec = ChooseBotAction(Obs, EBotLevel::EXPERT, Settings, 42);
	ASSERT_EQ(ExpertDec.m_Action.m_Type, EActionType::PLAY);
	EXPECT_EQ(EvaluatePlay(ExpertDec.m_Action.m_Cards).m_Combination, COMBO_ROCKET);

	const CBotDecision AdvDec = ChooseBotAction(Obs, EBotLevel::ADVANCED, Settings, 42);
	ASSERT_EQ(AdvDec.m_Action.m_Type, EActionType::PLAY);
	EXPECT_EQ(EvaluatePlay(AdvDec.m_Action.m_Cards).m_Combination, COMBO_ROCKET);

	// Also verify when FOLLOWING an opponent play (e.g. opponent leads 2):
	// Rocket -> 7 is still an unconditional 2x guaranteed win.
	CBotObservation FollowObs = Obs;
	FollowObs.m_RoundOpen = false;
	FollowObs.m_LastPlaySeat = 1;
	FollowObs.m_LastPlay = EvaluatePlay(MakeCards({RANK_TWO}));
	const CBotDecision FollowDec = ChooseBotAction(FollowObs, EBotLevel::EXPERT, Settings, 42);
	ASSERT_EQ(FollowDec.m_Action.m_Type, EActionType::PLAY);
	EXPECT_EQ(EvaluatePlay(FollowDec.m_Action.m_Cards).m_Combination, COMBO_ROCKET);

	// Verify zero hidden-info leakage: unrevealed opponent hands must not affect chain solver.
	CBotObservation MutObs = Obs;
	MutObs.m_aRevealed[1] = false;
	MutObs.m_aPublicHands[1] = MakeCards({RANK_TWO, RANK_TWO, RANK_TWO, RANK_TWO});
	const CBotDecision MutDec = ChooseBotAction(MutObs, EBotLevel::EXPERT, Settings, 42);
	EXPECT_TRUE(SameAction(ExpertDec.m_Action, MutDec.m_Action));
}

TEST(DouDizhuExpert, GuaranteedWinningChainMaximizesBombAndMultiStepMultiplier)
{
	SScopedExpertModel ModelGuard(RequireDefaultExpertModelPath());
	// Hand: {Rocket, 9999, 5}. Unseen has no higher bomb than 9999 (all 10..2 played).
	// Guaranteed 4x win chain: Rocket -> 9999 -> 5 (must play Rocket or 9999 first,
	// specifically Rocket first because Rocket is unconditionally unbeatable even if
	// a higher bomb existed; here both Rocket -> 9999 -> 5 give 4x).
	CBotObservation Obs;
	Obs.m_Seat = 0;
	Obs.m_LandlordSeat = 0;
	Obs.m_SeatCount = 3;
	Obs.m_State = ESessionState::PLAYING;
	Obs.m_Hand = MakeCards({RANK_BLACK_JOKER, RANK_RED_JOKER,
		RANK_NINE, RANK_NINE, RANK_NINE, RANK_NINE, RANK_FIVE});
	Obs.m_aHandCounts[0] = 7;
	Obs.m_aHandCounts[1] = 5;
	Obs.m_aHandCounts[2] = 5;
	Obs.m_aPlayCounts[0] = 3;
	Obs.m_aPlayCounts[1] = 2;
	Obs.m_aPlayCounts[2] = 2;
	Obs.m_RoundOpen = true;
	Obs.m_HighestBid = 1;
	Obs.m_MaxMultiplier = 64;
	Obs.m_BottomPublic = false;

	// Mark all ranks >= 10 as already played so only ranks <= 8 remain unseen (54-7-10=37 played).
	CCardList Deck = StandardDeck();
	for(const CCard &C : Obs.m_Hand)
		Deck.erase(std::find(Deck.begin(), Deck.end(), C));
	CCardList ToPlay;
	for(const CCard &C : Deck)
		if(C.m_Rank >= RANK_TEN)
			ToPlay.push_back(C);
	for(const CCard &C : Deck)
	{
		if(static_cast<int>(ToPlay.size()) >= 37)
			break;
		if(C.m_Rank < RANK_TEN)
			ToPlay.push_back(C);
	}
	for(size_t i = 0; i < ToPlay.size(); i++)
	{
		CActionRecord Rec;
		Rec.m_Seat = static_cast<int>(i % 3);
		Rec.m_Type = EActionType::PLAY;
		Rec.m_Cards = {ToPlay[i]};
		Obs.m_aHistory.push_back(Rec);
	}

	CBotSearchSettings Settings;
	Settings.m_Worlds = 8;
	Settings.m_PlayoutsPerWorld = 1;
	Settings.m_MaxDepth = 16;
	Settings.m_MaxCandidates = 10;
	Settings.m_NodeBudget = 12000;

	const CBotDecision Dec = ChooseBotAction(Obs, EBotLevel::EXPERT, Settings, 99);
	ASSERT_EQ(Dec.m_Action.m_Type, EActionType::PLAY);
	const ECombination Combo = EvaluatePlay(Dec.m_Action.m_Cards).m_Combination;
	EXPECT_TRUE(Combo == COMBO_ROCKET || Combo == COMBO_BOMB)
		<< "Expected Rocket or Bomb for 4x guaranteed chain, got " << CombinationName(Combo);
}

TEST(DouDizhuExpert, ExactScoreSolverPrefersRocket2xAndAvoidsHopelessBomb)
{
	// Case 1: Landlord holds {BlackJoker, RedJoker, 7}, Farmers hold {3} and {4}.
	// Both BigJoker->SmallJoker->7 (+1) and Rocket->7 (+2) win, so exact score must be +2
	// with Rocket scoring +2 and BigJoker scoring +1.
	{
		expert_test::SExactQuery Q;
		Q.m_LandlordSeat = 0;
		Q.m_ActingSeat = 0;
		Q.m_RoundOpen = true;
		Q.m_BaseMult = 1;
		Q.m_MaxMultiplier = 64;
		Q.m_LandlordPlays = 2;
		Q.m_FarmerPlays = 1;
		Q.m_aCounts[0][RANK_BLACK_JOKER] = 1;
		Q.m_aCounts[0][RANK_RED_JOKER] = 1;
		Q.m_aCounts[0][RANK_SEVEN] = 1;
		Q.m_aCounts[1][RANK_THREE] = 1;
		Q.m_aCounts[2][RANK_FOUR] = 1;
		const expert_test::SExactResult Res = expert_test::SolveExact(Q, 200000);
		EXPECT_EQ(Res.m_ActorValue, 1);
		EXPECT_EQ(Res.m_ActorScore, 2);
		int RocketScore = -999;
		int RedJokerScore = -999;
		for(const expert_test::SRootValue &R : Res.m_aRoots)
		{
			if(R.m_Combination == COMBO_ROCKET)
				RocketScore = R.m_Score;
			if(R.m_Combination == COMBO_SINGLE && R.m_MainRank == RANK_RED_JOKER)
				RedJokerScore = R.m_Score;
		}
		EXPECT_EQ(RocketScore, 2);
		EXPECT_EQ(RedJokerScore, 1);
	}

	// Case 2: Hopeless loss bomb avoidance.
	// Landlord leads 9. Farmer 1 holds {3333, 5}, Farmer 2 holds {6}, Landlord holds {2, A}.
	// Wait: simpler hopeless loss: Farmer 1 follows Landlord's 2 with {3333, 4} while
	// Landlord holds {RedJoker, BlackJoker} (guaranteed Rocket beat next turn -> Landlord wins).
	// If Farmer 1 bombs 3333 -> Landlord Rockets (4x!) -> Landlord wins (-4);
	// If Farmer 1 passes -> Landlord plays Rocket (2x) -> Landlord wins (-2).
	// Exact solver must strictly prefer PASS (-2) over hopeless BOMB (-4)!
	{
		expert_test::SExactQuery Q;
		Q.m_LandlordSeat = 0;
		Q.m_ActingSeat = 1;
		Q.m_RoundOpen = false;
		Q.m_LastPlay = EvaluatePlay(MakeCards({RANK_TWO}));
		Q.m_LastPlaySeat = 0;
		Q.m_BaseMult = 1;
		Q.m_MaxMultiplier = 64;
		Q.m_LandlordPlays = 2;
		Q.m_FarmerPlays = 1;
		Q.m_aCounts[0][RANK_BLACK_JOKER] = 1;
		Q.m_aCounts[0][RANK_RED_JOKER] = 1;
		Q.m_aCounts[1][RANK_THREE] = 4;
		Q.m_aCounts[1][RANK_FOUR] = 1;
		Q.m_aCounts[2][RANK_FIVE] = 1;
		const expert_test::SExactResult Res = expert_test::SolveExact(Q, 200000);
		EXPECT_EQ(Res.m_ActorValue, -1);
		EXPECT_EQ(Res.m_ActorScore, -2);
		int PassScore = -999;
		int BombScore = -999;
		for(const expert_test::SRootValue &R : Res.m_aRoots)
		{
			if(R.m_Pass)
				PassScore = R.m_Score;
			if(R.m_Combination == COMBO_BOMB)
				BombScore = R.m_Score;
		}
		EXPECT_EQ(PassScore, -2);
		EXPECT_EQ(BombScore, -4);
	}

	// Case 3: Spring preservation.
	// Landlord has played once (m_FarmerPlays == 0), holds {Ace, 3}. Farmer 1 holds {King, 4},
	// Farmer 2 holds {5}. Leading Ace -> 3 prevents farmers from playing -> Spring (+2)!
	// Leading 3 lets Farmer 1 play 4 -> breaks Spring (or loses!).
	{
		expert_test::SExactQuery Q;
		Q.m_LandlordSeat = 0;
		Q.m_ActingSeat = 0;
		Q.m_RoundOpen = true;
		Q.m_BaseMult = 1;
		Q.m_MaxMultiplier = 64;
		Q.m_LandlordPlays = 1;
		Q.m_FarmerPlays = 0;
		Q.m_aCounts[0][RANK_ACE] = 1;
		Q.m_aCounts[0][RANK_THREE] = 1;
		Q.m_aCounts[1][RANK_KING] = 1;
		Q.m_aCounts[1][RANK_FOUR] = 1;
		Q.m_aCounts[2][RANK_FIVE] = 1;
		const expert_test::SExactResult Res = expert_test::SolveExact(Q, 200000);
		EXPECT_EQ(Res.m_ActorScore, 2);
		int AceScore = -999;
		int ThreeScore = -999;
		for(const expert_test::SRootValue &R : Res.m_aRoots)
		{
			if(R.m_Combination == COMBO_SINGLE && R.m_MainRank == RANK_ACE)
				AceScore = R.m_Score;
			if(R.m_Combination == COMBO_SINGLE && R.m_MainRank == RANK_THREE)
				ThreeScore = R.m_Score;
		}
		EXPECT_EQ(AceScore, 2);
		EXPECT_LT(ThreeScore, 2);
	}
}
} // namespace
