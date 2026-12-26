#include <game/server/doudizhu/bot.h>
#include <game/server/doudizhu/bot_nn.h>
#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/rules.h>
#include <game/server/doudizhu/session.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

bool IsInterrupted()
{
	return false;
}

namespace
{
using namespace doudizhu;

constexpr int MAX_ACTIONS = 256;
constexpr int DZ_STATE_DIM = 484;
constexpr int EXT_STATE_DIM = 60;
constexpr int ACTION_DZ_DIM = 54;
constexpr int ACTION_EXT_DIM = 124;
constexpr int ORACLE_DIM = 168;
constexpr int V3_ORACLE_DIM = 180;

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

CBotSearchSettings ProductSettings()
{
	CBotSearchSettings Settings;
	Settings.m_Worlds = 12;
	Settings.m_PlayoutsPerWorld = 2;
	Settings.m_MaxDepth = 24;
	Settings.m_MaxCandidates = 10;
	Settings.m_NodeBudget = 12000;
	Settings.m_PassImpliesNoBeat = true;
	Settings.m_FairScheduling = false;
	return Settings;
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

uint64_t DecisionSeed(const CTableSession &Session, int Seat, ESessionState State)
{
	uint64_t Seed = (static_cast<uint64_t>(Session.HandIndex()) + 1) * 0x9E3779B97F4A7C15ULL;
	Seed ^= (static_cast<uint64_t>(Session.TickCount()) + 1) * 0xBF58476D1CE4E5B9ULL;
	Seed ^= (static_cast<uint64_t>(Seat) + 1) * 0x94D049BB133111EBULL;
	Seed ^= static_cast<uint64_t>(static_cast<int>(State)) * 0xD6E8FEB86659FD93ULL;
	return Seed;
}

void CountsToArray(const int *pCounts, float *pOut)
{
	for(int Rank = 0; Rank < 13; Rank++)
	{
		const int Count = std::max(0, std::min(4, pCounts[Rank]));
		for(int Suit = 0; Suit < 4; Suit++)
			pOut[Rank * 4 + Suit] = Suit < Count ? 1.0f : 0.0f;
	}
	pOut[52] = pCounts[RANK_BLACK_JOKER] > 0 ? 1.0f : 0.0f;
	pOut[53] = pCounts[RANK_RED_JOKER] > 0 ? 1.0f : 0.0f;
}

void CardsToArray(const CCardList &Cards, float *pOut)
{
	int aCounts[15] = {};
	for(const CCard &Card : Cards)
	{
		if(Card.m_Rank < RANK_COUNT)
			aCounts[Card.m_Rank]++;
	}
	CountsToArray(aCounts, pOut);
}

void CountCardsToMultiHot(const CCardList &Cards, float *pOut)
{
	int Counts[15] = {};
	for(const CCard &Card : Cards)
		Counts[Card.m_Rank]++;
	CountsToArray(Counts, pOut);
}

int DouZeroRole(int Seat, int LandlordSeat, int SeatCount)
{
	if(Seat == LandlordSeat)
		return 0;
	if(SeatCount != 3)
		return 1;
	return Seat == (LandlordSeat + 1) % SeatCount ? 1 : 2;
}

int DouZeroSeatOfRole(int Role, int LandlordSeat, int SeatCount)
{
	if(Role == 0)
		return LandlordSeat;
	if(Role == 1)
		return (LandlordSeat + 1) % SeatCount;
	return (LandlordSeat + 2) % SeatCount;
}

bool IsTeammateSeat(int A, int B, int LandlordSeat)
{
	return A != B && A != LandlordSeat && B != LandlordSeat;
}

struct SActionEntry
{
	bool m_Pass = false;
	CPlay m_Play;
	CCardList m_Cards;
	std::array<uint8_t, 15> m_aCounts{};
	float m_aDz[54] = {};
	float m_aExt[ACTION_EXT_DIM] = {};
	float m_aV3[V3_ACTION_DIM] = {};
};

struct SEnv
{
	CTableSession m_Session;
	bool m_Active = false;
	bool m_Done = false;
	int m_LandlordSeat = -1;
	int m_LandlordWon = 0;
	int m_LandlordDelta = 0;
	int m_BombCount = 0;
	int m_SpringFlag = 0;
	int m_aSeatDelta[3] = {};
	std::vector<SActionEntry> m_aActions;
	uint64_t m_CacheKey = 0;

	void InvalidateCache() { m_aActions.clear(); m_CacheKey = 0; }
};

struct SPool
{
	std::vector<std::unique_ptr<SEnv>> m_aEnvs;
};

uint64_t MakeCacheKey(const CTableSession &Session, int Seat)
{
	uint64_t Key = static_cast<uint64_t>(Session.HandIndex()) * 0x9E3779B97F4A7C15ULL;
	Key ^= static_cast<uint64_t>(Session.TickCount()) * 0xBF58476D1CE4E5B9ULL;
	Key ^= static_cast<uint64_t>(Seat + 17) * 0x94D049BB133111EBULL;
	Key ^= static_cast<uint64_t>(static_cast<int>(Session.State())) * 0xD6E8FEB86659FD93ULL;
	Key ^= static_cast<uint64_t>(Session.ActionHistory().size()) * 0x2545F4914F6CDD1DULL;
	Key ^= static_cast<uint64_t>(Session.LastPlaySeat() + 3) * 0xD1342543DE82EF95ULL;
	Key ^= static_cast<uint64_t>(Session.BombCount()) * 0xC4CEB9FE1A85EC53ULL;
	return Key;
}

void BuildActions(SEnv &Env, const CBotObservation &Observation)
{
	const uint64_t Key = MakeCacheKey(Env.m_Session, Observation.m_Seat);
	if(!Env.m_aActions.empty() && Env.m_CacheKey == Key)
		return;
	Env.m_aActions.clear();
	Env.m_CacheKey = Key;

	int aHandCounts[15] = {};
	for(const CCard &Card : Observation.m_Hand)
		aHandCounts[Card.m_Rank]++;
	const int HandEstPlays = EstimateRemainingPlays(Observation.m_Hand);

	int aPlayedTotal[15] = {};
	for(const CActionRecord &Rec : Observation.m_aHistory)
	{
		if(Rec.m_Type != EActionType::PLAY)
			continue;
		for(const CCard &Card : Rec.m_Cards)
			if(Card.m_Rank < RANK_COUNT)
				aPlayedTotal[Card.m_Rank]++;
	}
	int aUnseenCounts[15] = {};
	for(int Rank = 0; Rank < 15; Rank++)
		aUnseenCounts[Rank] = std::max(0, (Rank < 13 ? 4 : 1) - aHandCounts[Rank] - aPlayedTotal[Rank]);

	const CPlay Previous = Observation.m_RoundOpen ? CPlay() : Observation.m_LastPlay;
	const std::vector<CPlay> Responses = LegalResponses(Observation.m_Hand, Previous);
	for(const CPlay &Play : Responses)
	{
		SActionEntry Entry;
		Entry.m_Pass = false;
		Entry.m_Play = Play;
		Entry.m_Cards = Play.m_Cards;
		for(const CCard &Card : Play.m_Cards)
			Entry.m_aCounts[Card.m_Rank]++;
		bool Duplicate = false;
		for(const SActionEntry &Existing : Env.m_aActions)
		{
			if(!Existing.m_Pass && Existing.m_aCounts == Entry.m_aCounts)
			{
				Duplicate = true;
				break;
			}
		}
		if(Duplicate)
			continue;
		CardsToArray(Entry.m_Cards, Entry.m_aDz);
		for(int Index = 0; Index < 54; Index++)
			Entry.m_aExt[Index] = Entry.m_aDz[Index];
		int aAfter[15];
		for(int Rank = 0; Rank < 15; Rank++)
			aAfter[Rank] = aHandCounts[Rank] - static_cast<int>(Entry.m_aCounts[Rank]);
		CountsToArray(aAfter, &Entry.m_aExt[54]);
		for(int Index = 0; Index < 15; Index++)
			Entry.m_aExt[108 + Index] = 0.0f;
		const int Combo = static_cast<int>(Play.m_Combination);
		if(Combo >= 0 && Combo <= 14)
			Entry.m_aExt[108 + Combo] = 1.0f;
		Entry.m_aExt[123] = static_cast<int>(Play.m_Cards.size()) == static_cast<int>(Observation.m_Hand.size()) ? 1.0f : 0.0f;
		ExtractV3Action(Observation, Play, false, aHandCounts, HandEstPlays, aUnseenCounts, Entry.m_aV3);
		Env.m_aActions.push_back(Entry);
		if(static_cast<int>(Env.m_aActions.size()) >= MAX_ACTIONS)
			break;
	}
	if(!Observation.m_RoundOpen && static_cast<int>(Env.m_aActions.size()) < MAX_ACTIONS)
	{
		SActionEntry PassEntry;
		PassEntry.m_Pass = true;
		for(int Index = 0; Index < 54; Index++)
		{
			PassEntry.m_aDz[Index] = 0.0f;
			PassEntry.m_aExt[Index] = 0.0f;
		}
		CountsToArray(aHandCounts, &PassEntry.m_aExt[54]);
		for(int Index = 0; Index < 15; Index++)
			PassEntry.m_aExt[108 + Index] = 0.0f;
		PassEntry.m_aExt[108] = 1.0f;
		PassEntry.m_aExt[123] = 0.0f;
		ExtractV3Action(Observation, CPlay(), true, aHandCounts, HandEstPlays, aUnseenCounts, PassEntry.m_aV3);
		Env.m_aActions.push_back(PassEntry);
	}
}

int FindActionIndex(const SEnv &Env, const CAction &Action)
{
	std::array<uint8_t, 15> Counts{};
	if(Action.m_Type == EActionType::PLAY)
	{
		for(const CCard &Card : Action.m_Cards)
			Counts[Card.m_Rank]++;
	}
	for(size_t Index = 0; Index < Env.m_aActions.size(); Index++)
	{
		const SActionEntry &Entry = Env.m_aActions[Index];
		if(Action.m_Type == EActionType::PASS && Entry.m_Pass)
			return static_cast<int>(Index);
		if(Action.m_Type == EActionType::PLAY && !Entry.m_Pass && Entry.m_aCounts == Counts)
			return static_cast<int>(Index);
	}
	return -1;
}

int ApplyStateAction(CTableSession &Session, const CBotObservation &Observation, const CBotDecision &Decision)
{
	const ESessionState State = Session.State();
	const int Seat = Observation.m_Seat;
	char aError[128] = "";
	bool Applied = false;
	if(State == ESessionState::BIDDING)
		Applied = Session.Bid(Seat, Decision.m_Action.m_Value, aError, sizeof(aError));
	else if(State == ESessionState::ROBBING)
		Applied = Decision.m_Action.m_Type == EActionType::ROB ? Session.Rob(Seat, aError, sizeof(aError)) :
																  Session.DeclineRob(Seat, aError, sizeof(aError));
	else if(State == ESessionState::REVEAL)
		Applied = Decision.m_Action.m_Type == EActionType::REVEAL ? Session.Reveal(Seat, aError, sizeof(aError)) :
																	 Session.DeclineReveal(aError, sizeof(aError));
	else if(State == ESessionState::PLAYING)
		Applied = Decision.m_Action.m_Type == EActionType::PLAY ? Session.Play(Seat, Decision.m_Action.m_Cards, aError, sizeof(aError)) :
																   Session.Pass(Seat, aError, sizeof(aError));
	return Applied ? 0 : -1;
}

void FillZ(const CBotObservation &Observation, float *pZ)
{
	for(int Index = 0; Index < 5 * 162; Index++)
		pZ[Index] = 0.0f;

	float aHistory[15 * 54];
	int MoveCount = 0;
	for(const CActionRecord &Rec : Observation.m_aHistory)
	{
		if(Rec.m_Type != EActionType::PLAY && Rec.m_Type != EActionType::PASS)
			continue;
		if(MoveCount >= 15)
		{
			std::memmove(aHistory, aHistory + 54, sizeof(float) * 14 * 54);
			MoveCount = 14;
		}
		float *pSlot = aHistory + MoveCount * 54;
		if(Rec.m_Type == EActionType::PLAY)
			CardsToArray(Rec.m_Cards, pSlot);
		else
		{
			for(int Index = 0; Index < 54; Index++)
				pSlot[Index] = 0.0f;
		}
		MoveCount++;
	}
	const int Pad = 15 - MoveCount;
	for(int Move = 0; Move < MoveCount; Move++)
	{
		for(int Index = 0; Index < 54; Index++)
			pZ[(Pad + Move) * 54 + Index] = aHistory[Move * 54 + Index];
	}
}

void FillDZState(const CBotObservation &Observation, float *pOut, int Role)
{
	const int L = Observation.m_LandlordSeat;
	const int SeatCount = Observation.m_SeatCount;
	const int LDown = DouZeroSeatOfRole(1, L, SeatCount);
	const int LUp = DouZeroSeatOfRole(2, L, SeatCount);
	const int Mate = Role == 1 ? LUp : LDown;

	for(int Index = 0; Index < DZ_STATE_DIM; Index++)
		pOut[Index] = 0.0f;

	int aPlayedCounts[3][15] = {};
	int aLastMoveCounts[3][15] = {};
	int aTotalPlayed[15] = {};
	for(const CActionRecord &Rec : Observation.m_aHistory)
	{
		if(Rec.m_Type != EActionType::PLAY && Rec.m_Type != EActionType::PASS)
			continue;
		if(Rec.m_Seat < 0 || Rec.m_Seat >= 3)
			continue;
		if(Rec.m_Type == EActionType::PLAY)
		{
			for(int Rank = 0; Rank < 15; Rank++)
				aLastMoveCounts[Rec.m_Seat][Rank] = 0;
			for(const CCard &Card : Rec.m_Cards)
			{
				aPlayedCounts[Rec.m_Seat][Card.m_Rank]++;
				aTotalPlayed[Card.m_Rank]++;
				aLastMoveCounts[Rec.m_Seat][Card.m_Rank]++;
			}
		}
		else
		{
			for(int Rank = 0; Rank < 15; Rank++)
				aLastMoveCounts[Rec.m_Seat][Rank] = 0;
		}
	}

	int aMyCounts[15] = {};
	float aMyHand[54];
	CardsToArray(Observation.m_Hand, aMyHand);
	for(const CCard &Card : Observation.m_Hand)
		aMyCounts[Card.m_Rank]++;

	// other_hand_cards = deck - my_hand - all_played (exact rank counts)
	int aOtherCounts[15] = {};
	for(int Rank = 0; Rank < 15; Rank++)
	{
		const int DeckCount = Rank < 13 ? 4 : 1;
		aOtherCounts[Rank] = std::max(0, DeckCount - aMyCounts[Rank] - aTotalPlayed[Rank]);
	}
	float aOtherHand[54];
	CountsToArray(aOtherCounts, aOtherHand);

	// last_action = last valid play of the current trick (0 when round open)
	float aLastAction[54] = {};
	if(!Observation.m_RoundOpen)
		CardsToArray(Observation.m_LastPlay.m_Cards, aLastAction);

	float aPlayedL[54], aPlayedLDown[54], aPlayedLUp[54], aPlayedMate[54];
	float aLastMoveL[54], aLastMoveMate[54];
	CountsToArray(aPlayedCounts[L], aPlayedL);
	CountsToArray(aPlayedCounts[LDown], aPlayedLDown);
	CountsToArray(aPlayedCounts[LUp], aPlayedLUp);
	CountsToArray(aPlayedCounts[Mate], aPlayedMate);
	CountsToArray(aLastMoveCounts[L], aLastMoveL);
	CountsToArray(aLastMoveCounts[Mate], aLastMoveMate);

	int Offset = 0;
	auto Append54 = [&](const float *pSrc) {
		for(int Index = 0; Index < 54; Index++)
			pOut[Offset + Index] = pSrc[Index];
		Offset += 54;
	};
	auto AppendHandCountOneHot = [&](int Count, int MaxCards) {
		const int Clamped = std::max(1, std::min(MaxCards, Count));
		pOut[Offset + Clamped - 1] = 1.0f;
		Offset += MaxCards;
	};

	if(Role == 0)
	{
		Append54(aMyHand);
		Append54(aOtherHand);
		Append54(aLastAction);
		Append54(aPlayedLUp);
		Append54(aPlayedLDown);
		AppendHandCountOneHot(Observation.m_aHandCounts[LUp], 17);
		AppendHandCountOneHot(Observation.m_aHandCounts[LDown], 17);
		const int Bombs = std::max(0, std::min(14, Observation.m_BombCount));
		pOut[Offset + Bombs] = 1.0f;
		Offset += 15;
	}
	else
	{
		Append54(aMyHand);
		Append54(aOtherHand);
		Append54(aPlayedL);
		Append54(aPlayedMate);
		Append54(aLastAction);
		Append54(aLastMoveL);
		Append54(aLastMoveMate);
		AppendHandCountOneHot(Observation.m_aHandCounts[L], 20);
		AppendHandCountOneHot(Observation.m_aHandCounts[Mate], 17);
		const int Bombs = std::max(0, std::min(14, Observation.m_BombCount));
		pOut[Offset + Bombs] = 1.0f;
		Offset += 15;
	}
}

void FillExtContext(const CBotObservation &Observation, float *pOut, int Role)
{
	for(int Index = 0; Index < EXT_STATE_DIM; Index++)
		pOut[Index] = 0.0f;
	const int Seat = Observation.m_Seat;
	const int L = Observation.m_LandlordSeat;
	const int SeatCount = Observation.m_SeatCount;
	const int LDown = DouZeroSeatOfRole(1, L, SeatCount);
	const int LUp = DouZeroSeatOfRole(2, L, SeatCount);

	if(Role != 0)
	{
		if(Observation.m_aRevealed[L] && !Observation.m_aPublicHands[L].empty())
		{
			CardsToArray(Observation.m_aPublicHands[L], &pOut[0]);
		}
		else if(Observation.m_BottomPublic && !Observation.m_BottomCards.empty())
		{
			// Unplayed bottom cards known to belong to the landlord.
			CCardList Remaining;
			for(const CCard &Card : Observation.m_BottomCards)
			{
				bool Played = false;
				for(const CActionRecord &Rec : Observation.m_aHistory)
				{
					if(Rec.m_Type != EActionType::PLAY)
						continue;
					if(std::find(Rec.m_Cards.begin(), Rec.m_Cards.end(), Card) != Rec.m_Cards.end())
					{
						Played = true;
						break;
					}
				}
				if(!Played)
					Remaining.push_back(Card);
			}
			CardsToArray(Remaining, &pOut[0]);
		}
		pOut[54] = Observation.m_aRevealed[L] ? 1.0f : 0.0f;
	}
	else
	{
		pOut[58] = Observation.m_aRevealed[L] ? 1.0f : 0.0f;
	}
	pOut[55] = Observation.m_aDoubled[L] ? 1.0f : 0.0f;
	pOut[56] = Observation.m_aDoubled[LDown] ? 1.0f : 0.0f;
	pOut[57] = Observation.m_aDoubled[LUp] ? 1.0f : 0.0f;
	if(Role != 0 && !Observation.m_RoundOpen && Observation.m_LastPlaySeat >= 0)
		pOut[58] = IsTeammateSeat(Observation.m_LastPlaySeat, Seat, L) ? 1.0f : 0.0f;
	pOut[59] = Observation.m_RoundOpen ? 1.0f : 0.0f;
}

void FillOracle(const CTableSession &Session, float *pOut)
{
	const int L = Session.LandlordSeat();
	const int LDown = DouZeroSeatOfRole(1, L, Session.SeatCount());
	const int LUp = DouZeroSeatOfRole(2, L, Session.SeatCount());
	const int aSeats[3] = {L, LDown, LUp};
	for(int Role = 0; Role < 3; Role++)
	{
		const CCardList &Hand = Session.Seat(aSeats[Role]).m_Hand;
		CountCardsToMultiHot(Hand, &pOut[Role * 54]);
		const int Plays = EstimateRemainingPlays(Hand);
		const int Cards = static_cast<int>(Hand.size());
		pOut[162 + Role * 2] = static_cast<float>(Plays) / 10.0f;
		pOut[163 + Role * 2] = static_cast<float>(Cards) / 20.0f;
	}
}

int ResetEnv(SEnv &Env, uint64_t Seed0, uint64_t Seed1, int RevealMode)
{
	Env = SEnv();
	uint64_t aSeed[2] = {Seed0, Seed1};
	for(int Attempt = 0; Attempt < 16; Attempt++)
	{
		CTableSession Session;
		if(!Session.Init(FastConfig(), aSeed))
			return -1;
		for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
			Session.SetBot(Seat, true);
		char aStartError[128] = "";
		if(!Session.TryStartFullTable(aStartError, sizeof(aStartError)))
			return -2;

		bool Redealt = false;
		bool Failed = false;
		for(int Step = 0; Step < 300; Step++)
		{
			const ESessionState State = Session.State();
			if(State == ESessionState::LOBBY)
			{
				Redealt = true;
				break;
			}
			if(State == ESessionState::SETTLING)
			{
				Failed = true;
				break;
			}
			if(State == ESessionState::DEALING || State == ESessionState::BOTTOM_REVEAL)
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
			if(State == ESessionState::PLAYING)
			{
				Env.m_LandlordSeat = Session.LandlordSeat();
				Env.m_Session = std::move(Session);
				Env.m_Active = true;
				Env.m_Done = false;
				Env.m_LandlordSeat = Env.m_Session.LandlordSeat();
				return 0;
			}
			CBotObservation Obs = ObservationFromSession(Session, Seat);
			const uint64_t Seed = DecisionSeed(Session, Seat, State);
			CBotDecision Decision;
			if(State == ESessionState::REVEAL && RevealMode != 0)
			{
				Decision.m_Action.m_Seat = Seat;
				Decision.m_Action.m_Type = (RevealMode == 1) ? EActionType::REVEAL : EActionType::PASS;
			}
			else
			{
				Decision = ChooseBotAction(Obs, EBotLevel::BASIC, ProductSettings(), Seed);
			}
			if(ApplyStateAction(Session, Obs, Decision) != 0)
			{
				Failed = true;
				break;
			}
		}
		if(Failed)
			return -3;
		if(Redealt)
		{
			aSeed[0] += 1;
			aSeed[1] += 131;
			continue;
		}
		Env.m_LandlordSeat = Session.LandlordSeat();
		Env.m_Session = std::move(Session);
		Env.m_Active = true;
		Env.m_Done = false;
		return 0;
	}
	return -4;
}

} // namespace

extern "C"
{
void *sim_create(int n_envs)
{
	if(n_envs <= 0)
		n_envs = 1;
	SPool *pPool = new SPool();
	pPool->m_aEnvs.resize(static_cast<size_t>(n_envs));
	for(int Index = 0; Index < n_envs; Index++)
		pPool->m_aEnvs[Index] = std::make_unique<SEnv>();
	return pPool;
}

void sim_destroy(void *handle)
{
	delete static_cast<SPool *>(handle);
}

int sim_reset(void *handle, int env_idx, uint64_t seed0, uint64_t seed1, int reveal_mode)
{
	SPool *pPool = static_cast<SPool *>(handle);
	if(!pPool || env_idx < 0 || env_idx >= static_cast<int>(pPool->m_aEnvs.size()))
		return -10;
	return ResetEnv(*pPool->m_aEnvs[env_idx], seed0, seed1, reveal_mode);
}

int sim_get_obs(void *handle, int env_idx, int *p_seat, int *p_role, int *p_landlord_seat,
	float *p_z, float *p_x_dz, float *p_x_ext, int *p_num_actions,
	float *p_actions_dz, float *p_actions_ext, float *p_oracle)
{
	SPool *pPool = static_cast<SPool *>(handle);
	if(!pPool || env_idx < 0 || env_idx >= static_cast<int>(pPool->m_aEnvs.size()))
		return -10;
	SEnv &Env = *pPool->m_aEnvs[env_idx];
	if(!Env.m_Active || Env.m_Session.State() != ESessionState::PLAYING)
		return -11;
	const int Seat = Env.m_Session.ActingSeat();
	if(Seat < 0)
		return -12;
	const CBotObservation Obs = ObservationFromSession(Env.m_Session, Seat);
	const int Role = DouZeroRole(Seat, Obs.m_LandlordSeat, Obs.m_SeatCount);
	BuildActions(Env, Obs);
	if(p_seat) *p_seat = Seat;
	if(p_role) *p_role = Role;
	if(p_landlord_seat) *p_landlord_seat = Obs.m_LandlordSeat;
	if(p_z) FillZ(Obs, p_z);
	if(p_x_dz) FillDZState(Obs, p_x_dz, Role);
	if(p_x_ext) FillExtContext(Obs, p_x_ext, Role);
	const int NumActions = static_cast<int>(Env.m_aActions.size());
	if(p_num_actions) *p_num_actions = NumActions;
	if(p_actions_dz && p_actions_ext)
	{
		for(int Index = 0; Index < NumActions; Index++)
		{
			std::memcpy(p_actions_dz + Index * ACTION_DZ_DIM, Env.m_aActions[Index].m_aDz, sizeof(float) * ACTION_DZ_DIM);
			std::memcpy(p_actions_ext + Index * ACTION_EXT_DIM, Env.m_aActions[Index].m_aExt, sizeof(float) * ACTION_EXT_DIM);
		}
	}
	if(p_oracle) FillOracle(Env.m_Session, p_oracle);
	return NumActions;
}

int sim_step(void *handle, int env_idx, int action_idx, int *p_done, int *p_landlord_won, int *p_landlord_delta, int *p_bomb_count)
{
	SPool *pPool = static_cast<SPool *>(handle);
	if(!pPool || env_idx < 0 || env_idx >= static_cast<int>(pPool->m_aEnvs.size()))
		return -10;
	SEnv &Env = *pPool->m_aEnvs[env_idx];
	if(!Env.m_Active || Env.m_Session.State() != ESessionState::PLAYING)
		return -11;
	const int Seat = Env.m_Session.ActingSeat();
	const CBotObservation Obs = ObservationFromSession(Env.m_Session, Seat);
	BuildActions(Env, Obs);
	if(action_idx < 0 || action_idx >= static_cast<int>(Env.m_aActions.size()))
		return -13;
	const SActionEntry &Entry = Env.m_aActions[action_idx];
	char aError[128] = "";
	bool Applied = false;
	if(Entry.m_Pass)
		Applied = Env.m_Session.Pass(Seat, aError, sizeof(aError));
	else
		Applied = Env.m_Session.Play(Seat, Entry.m_Cards, aError, sizeof(aError));
	if(!Applied)
		return -14;
	Env.InvalidateCache();
	if(Env.m_Session.State() == ESessionState::SETTLING)
	{
		Env.m_Done = true;
		const CSettleResult &Settle = Env.m_Session.SettleResult();
		Env.m_LandlordWon = Settle.m_LandlordWon ? 1 : 0;
		Env.m_LandlordDelta = Settle.m_aDelta[Env.m_Session.LandlordSeat()];
		Env.m_BombCount = Env.m_Session.BombCount();
	}
	if(p_done) *p_done = Env.m_Done ? 1 : 0;
	if(p_landlord_won) *p_landlord_won = Env.m_LandlordWon;
	if(p_landlord_delta) *p_landlord_delta = Env.m_LandlordDelta;
	if(p_bomb_count) *p_bomb_count = Env.m_BombCount;
	return 0;
}

int sim_bot_action(void *handle, int env_idx, int bot_level, uint64_t seed)
{
	SPool *pPool = static_cast<SPool *>(handle);
	if(!pPool || env_idx < 0 || env_idx >= static_cast<int>(pPool->m_aEnvs.size()))
		return -10;
	SEnv &Env = *pPool->m_aEnvs[env_idx];
	if(!Env.m_Active || Env.m_Session.State() != ESessionState::PLAYING)
		return -11;
	const int Seat = Env.m_Session.ActingSeat();
	const CBotObservation Obs = ObservationFromSession(Env.m_Session, Seat);
	BuildActions(Env, Obs);
	const EBotLevel Level = static_cast<EBotLevel>(std::max(0, std::min(2, bot_level)));
	const CBotDecision Decision = ChooseBotAction(Obs, Level, ProductSettings(), seed);
	return FindActionIndex(Env, Decision.m_Action);
}

int sim_get_hands(void *handle, int env_idx, int *p_out_cards, int max_cards)
{
	SPool *pPool = static_cast<SPool *>(handle);
	if(!pPool || env_idx < 0 || env_idx >= static_cast<int>(pPool->m_aEnvs.size()))
		return -10;
	SEnv &Env = *pPool->m_aEnvs[env_idx];
	if(!Env.m_Active)
		return -11;
	int Written = 0;
	for(int Seat = 0; Seat < 3 && Written + 20 <= max_cards; Seat++)
	{
		const CCardList &Hand = Env.m_Session.Seat(Seat).m_Hand;
		p_out_cards[Written++] = static_cast<int>(Hand.size());
		for(const CCard &Card : Hand)
			p_out_cards[Written++] = Card.m_Rank * 4 + Card.m_Suit;
	}
	return Written;
}

int sim_is_done(void *handle, int env_idx)
{
	SPool *pPool = static_cast<SPool *>(handle);
	if(!pPool || env_idx < 0 || env_idx >= static_cast<int>(pPool->m_aEnvs.size()))
		return 0;
	return pPool->m_aEnvs[env_idx]->m_Done ? 1 : 0;
}

// Raw public state + full hands for parity verification and offline training.
// Layout of p_out (4096 ints is enough for a full hand):
//   [0] n_history_records
//   [1] landlord_seat
//   [2] acting_seat
//   [3] round_open (0/1)
//   [4] last_play_seat
//   [5] bomb_count
//   [6] n_bottom_cards
//   [7..9] bottom cards (rank*4+suit, or -1)
//   [10..12] hand sizes for seats 0..2
//   [13..15] doubled flags 0..2
//   [16..18] revealed flags 0..2
//   [19..21] n_cards in last_play for seats 0..2? (unused, reserve 3)
//   [22] n_last_play_cards
//   [23..42] last_play cards (max 20)
//   [43..82] hand cards seat 0 (20 slots)
//   [83..122] hand cards seat 1 (20 slots)
//   [123..162] hand cards seat 2 (20 slots)
//   [163 ...] history records, each encoded as 22 ints:
//       [seat, type (0 pass / 1 play), n_cards, card0..card18]
int sim_get_raw_state(void *handle, int env_idx, int *p_out, int out_len)
{
	SPool *pPool = static_cast<SPool *>(handle);
	if(!pPool || env_idx < 0 || env_idx >= static_cast<int>(pPool->m_aEnvs.size()))
		return -10;
	SEnv &Env = *pPool->m_aEnvs[env_idx];
	if(!Env.m_Active)
		return -11;
	if(out_len < 256)
		return -12;
	for(int Index = 0; Index < out_len; Index++)
		p_out[Index] = 0;
	const CTableSession &S = Env.m_Session;
	p_out[1] = S.LandlordSeat();
	p_out[2] = S.State() == ESessionState::PLAYING ? S.ActingSeat() : -1;
	p_out[3] = S.IsRoundOpen() ? 1 : 0;
	p_out[4] = S.LastPlaySeat();
	p_out[5] = S.BombCount();
	p_out[6] = static_cast<int>(S.BottomCards().size());
	for(int Index = 0; Index < 3; Index++)
	{
		p_out[7 + Index] = Index < static_cast<int>(S.BottomCards().size()) ?
							   S.BottomCards()[Index].m_Rank * 5 + S.BottomCards()[Index].m_Suit :
							   -1;
	}
	for(int Seat = 0; Seat < 3; Seat++)
	{
		const CCardList &Hand = S.Seat(Seat).m_Hand;
		p_out[10 + Seat] = static_cast<int>(Hand.size());
		p_out[13 + Seat] = S.Seat(Seat).m_Doubled ? 1 : 0;
		p_out[16 + Seat] = S.Seat(Seat).m_Revealed ? 1 : 0;
		for(size_t Index = 0; Index < Hand.size() && Index < 20; Index++)
			p_out[43 + Seat * 40 + static_cast<int>(Index)] = Hand[Index].m_Rank * 5 + Hand[Index].m_Suit;
	}
	const CPlay &Last = S.LastPlay();
	p_out[22] = static_cast<int>(Last.m_Cards.size());
	for(size_t Index = 0; Index < Last.m_Cards.size() && Index < 20; Index++)
		p_out[23 + static_cast<int>(Index)] = Last.m_Cards[Index].m_Rank * 5 + Last.m_Cards[Index].m_Suit;

	int Count = 0;
	for(const CActionRecord &Rec : S.ActionHistory())
	{
		if(Rec.m_Type != EActionType::PLAY && Rec.m_Type != EActionType::PASS)
			continue;
		if(163 + (Count + 1) * 22 > out_len)
			break;
		int *pRec = p_out + 163 + Count * 22;
		pRec[0] = Rec.m_Seat;
		pRec[1] = Rec.m_Type == EActionType::PLAY ? 1 : 0;
		pRec[2] = static_cast<int>(Rec.m_Cards.size());
		for(size_t Index = 0; Index < Rec.m_Cards.size() && Index < 19; Index++)
			pRec[3 + static_cast<int>(Index)] = Rec.m_Cards[Index].m_Rank * 5 + Rec.m_Cards[Index].m_Suit;
		Count++;
	}
	p_out[0] = Count;
	return 0;
}
} // extern "C"

namespace
{
struct SSimRng
{
	uint64_t m_State;
	explicit SSimRng(uint64_t Seed) : m_State(Seed) {}
	uint64_t Next()
	{
		uint64_t Z = (m_State += 0x9E3779B97F4A7C15ULL);
		Z = (Z ^ (Z >> 30)) * 0xBF58476D1CE4E5B9ULL;
		Z = (Z ^ (Z >> 27)) * 0x94D049BB133111EBULL;
		return Z ^ (Z >> 31);
	}
	int Below(int Bound) { return Bound <= 1 ? 0 : static_cast<int>((Next() >> 32) % static_cast<uint64_t>(Bound)); }
	double Unit() { return static_cast<double>(Next() >> 11) * (1.0 / 9007199254740992.0); }
};

void FillBeliefTargetV3(const CTableSession &Session, int Seat, int Role, float *pOut)
{
	const int L = Session.LandlordSeat();
	const int SeatCount = Session.SeatCount();
	const int LDown = DouZeroSeatOfRole(1, L, SeatCount);
	const int LUp = DouZeroSeatOfRole(2, L, SeatCount);
	const int Other1 = Role == 0 ? LDown : L;
	const int Other2 = Role == 0 ? LUp : (Role == 1 ? LUp : LDown);
	CountCardsToMultiHot(Session.Seat(Other1).m_Hand, pOut);
	CountCardsToMultiHot(Session.Seat(Other2).m_Hand, pOut + 54);
}

void FillOracleV3(const CTableSession &Session, int Role, float *pOut, float *pCampPlaysGap)
{
	const int L = Session.LandlordSeat();
	const int SeatCount = Session.SeatCount();
	const int LDown = DouZeroSeatOfRole(1, L, SeatCount);
	const int LUp = DouZeroSeatOfRole(2, L, SeatCount);
	const int aSeats[3] = {L, LDown, LUp};
	int aPlays[3] = {};
	for(int R = 0; R < 3; R++)
	{
		const CCardList &Hand = Session.Seat(aSeats[R]).m_Hand;
		CountCardsToMultiHot(Hand, &pOut[R * 54]);
		int aCnt[15] = {};
		for(const CCard &Card : Hand)
			if(Card.m_Rank < RANK_COUNT)
				aCnt[Card.m_Rank]++;
		const int Plays = EstimateRemainingPlays(Hand);
		aPlays[R] = Plays;
		int Bombs = 0, Singles = 0;
		for(int K = 0; K < 15; K++)
		{
			if(aCnt[K] == 4) Bombs++;
			else if(aCnt[K] == 1) Singles++;
		}
		const bool HasRocket = aCnt[RANK_BLACK_JOKER] > 0 && aCnt[RANK_RED_JOKER] > 0;
		const int Ctrl = aCnt[RANK_ACE] + aCnt[RANK_TWO] + aCnt[RANK_BLACK_JOKER] + aCnt[RANK_RED_JOKER];
		float *pS = pOut + 162 + R * 6;
		pS[0] = static_cast<float>(Plays) / 12.0f;
		pS[1] = static_cast<float>(Hand.size()) / 20.0f;
		pS[2] = static_cast<float>(Bombs) / 4.0f;
		pS[3] = HasRocket ? 1.0f : 0.0f;
		pS[4] = static_cast<float>(Ctrl) / 8.0f;
		pS[5] = static_cast<float>(Singles) / 12.0f;
	}
	if(pCampPlaysGap)
	{
		const float LandlordPlays = static_cast<float>(aPlays[0]);
		const float BestFarmerPlays = static_cast<float>(std::min(aPlays[1], aPlays[2]));
		// Positive = acting camp is closer to emptying hand than opposing camp.
		*pCampPlaysGap = (Role == 0) ? (BestFarmerPlays - LandlordPlays) : (LandlordPlays - BestFarmerPlays);
	}
}

int ResetEnvV3(SEnv &Env, uint64_t Seed0, uint64_t Seed1, int RevealMode, int BidMode)
{
	if(BidMode == 1)
		return ResetEnv(Env, Seed0, Seed1, RevealMode);

	Env = SEnv();
	uint64_t aSeed[2] = {Seed0, Seed1};
	SSimRng Rng(Seed0 ^ (Seed1 * 0x9E3779B97F4A7C15ULL));
	for(int Attempt = 0; Attempt < 16; Attempt++)
	{
		CTableSession Session;
		if(!Session.Init(FastConfig(), aSeed))
			return -1;
		for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
			Session.SetBot(Seat, true);
		char aStartError[128] = "";
		if(!Session.TryStartFullTable(aStartError, sizeof(aStartError)))
			return -2;

		bool Redealt = false;
		bool Failed = false;
		for(int Step = 0; Step < 300; Step++)
		{
			const ESessionState State = Session.State();
			if(State == ESessionState::LOBBY)
			{
				Redealt = true;
				break;
			}
			if(State == ESessionState::SETTLING)
			{
				Failed = true;
				break;
			}
			if(State == ESessionState::DEALING || State == ESessionState::BOTTOM_REVEAL)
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
			if(State == ESessionState::PLAYING)
			{
				Env.m_LandlordSeat = Session.LandlordSeat();
				Env.m_Session = std::move(Session);
				Env.m_Active = true;
				Env.m_Done = false;
				return 0;
			}
			CBotObservation Obs = ObservationFromSession(Session, Seat);
			CBotDecision Decision;
			Decision.m_Action.m_Seat = Seat;
			const int Str = HandStrength(Obs.m_Hand) + (Rng.Below(13) - 6);
			if(State == ESessionState::BIDDING)
			{
				int Desired = 0;
				if(Str >= 28) Desired = 3;
				else if(Str >= 22) Desired = 2;
				else if(Str >= 16) Desired = 1;
				if(Rng.Unit() < 0.12)
					Desired = Rng.Below(4);
				const int Val = Desired > Obs.m_HighestBid ? Desired : 0;
				Decision.m_Action.m_Type = EActionType::BID;
				Decision.m_Action.m_Value = Val;
			}
			else if(State == ESessionState::ROBBING)
			{
				const bool DoRob = Obs.m_RobEnabled && (Str >= 26 || Rng.Unit() < 0.15);
				Decision.m_Action.m_Type = DoRob ? EActionType::ROB : EActionType::DECLINE_ROB;
			}
			else if(State == ESessionState::REVEAL)
			{
				bool DoReveal = false;
				if(RevealMode == 1)
					DoReveal = true;
				else if(RevealMode == 2)
					DoReveal = (Str >= 30) || (Rng.Unit() < 0.15);
				Decision.m_Action.m_Type = DoReveal ? EActionType::REVEAL : EActionType::PASS;
			}
			if(ApplyStateAction(Session, Obs, Decision) != 0)
			{
				Failed = true;
				break;
			}
		}
		if(Failed)
			return -3;
		if(Redealt)
		{
			aSeed[0] += 1;
			aSeed[1] += 131;
			continue;
		}
		Env.m_LandlordSeat = Session.LandlordSeat();
		Env.m_Session = std::move(Session);
		Env.m_Active = true;
		Env.m_Done = false;
		return 0;
	}
	return -4;
}

template<typename Fn>
void ParallelFor(int Count, int MaxThreads, Fn &&Func)
{
	if(Count <= 0)
		return;
	const int Threads = std::max(1, std::min(MaxThreads, Count / 4));
	if(Threads <= 1)
	{
		for(int i = 0; i < Count; i++)
			Func(i);
		return;
	}
	std::vector<std::thread> Workers;
	Workers.reserve(static_cast<size_t>(Threads));
	for(int T = 0; T < Threads; T++)
	{
		const int Begin = (Count * T) / Threads;
		const int End = (Count * (T + 1)) / Threads;
		Workers.emplace_back([Begin, End, &Func]() {
			for(int i = Begin; i < End; i++)
				Func(i);
		});
	}
	for(std::thread &W : Workers)
		W.join();
}
} // namespace

extern "C"
{
int sim_reset_v3_batch(void *handle, int count, const int *p_env_indices,
	const uint64_t *p_seed0, const uint64_t *p_seed1, const int *p_reveal_modes,
	const int *p_bid_modes, int num_threads, int *p_out_rc)
{
	SPool *pPool = static_cast<SPool *>(handle);
	if(!pPool || count <= 0 || !p_env_indices || !p_seed0 || !p_seed1 || !p_reveal_modes || !p_bid_modes)
		return -10;
	const int PoolSize = static_cast<int>(pPool->m_aEnvs.size());
	ParallelFor(count, std::max(1, num_threads), [&](int k) {
		const int Idx = p_env_indices[k];
		int Rc = -10;
		if(Idx >= 0 && Idx < PoolSize)
			Rc = ResetEnvV3(*pPool->m_aEnvs[Idx], p_seed0[k], p_seed1[k], p_reveal_modes[k], p_bid_modes[k]);
		if(p_out_rc)
			p_out_rc[k] = Rc;
	});
	return 0;
}

int sim_get_obs_v3_batch(void *handle, int count, const int *p_env_indices, int num_threads,
	int *p_seats, int *p_roles, int *p_landlords,
	float *p_cards, float *p_z, float *p_ctx,
	float *p_belief_mask, float *p_belief_known, float *p_belief_target,
	float *p_x_dz, float *p_oracle, float *p_camp_plays_gap,
	int *p_act_counts, int *p_act_offsets,
	float *p_actions_v3, float *p_actions_dz, int max_total_actions)
{
	SPool *pPool = static_cast<SPool *>(handle);
	if(!pPool || count <= 0 || !p_env_indices)
		return -10;
	const int PoolSize = static_cast<int>(pPool->m_aEnvs.size());
	std::vector<int> aCounts(static_cast<size_t>(count), 0);

	// Pass 1 (parallel): build actions + extract all fixed-size state tensors.
	ParallelFor(count, std::max(1, num_threads), [&](int k) {
		const int Idx = p_env_indices[k];
		if(Idx < 0 || Idx >= PoolSize)
			return;
		SEnv &Env = *pPool->m_aEnvs[Idx];
		if(!Env.m_Active || Env.m_Session.State() != ESessionState::PLAYING)
			return;
		const int Seat = Env.m_Session.ActingSeat();
		if(Seat < 0)
			return;
		const CBotObservation Obs = ObservationFromSession(Env.m_Session, Seat);
		int Role = 0;
		ExtractV3State(Obs,
			p_cards ? p_cards + static_cast<size_t>(k) * V3_CARD_MATRIX_DIM : nullptr,
			p_z ? p_z + static_cast<size_t>(k) * V3_HIST_DIM : nullptr,
			p_ctx ? p_ctx + static_cast<size_t>(k) * V3_CTX_DIM : nullptr,
			p_belief_mask ? p_belief_mask + static_cast<size_t>(k) * V3_BELIEF_DIM : nullptr,
			p_belief_known ? p_belief_known + static_cast<size_t>(k) * V3_BELIEF_DIM : nullptr,
			&Role);
		if(p_seats) p_seats[k] = Seat;
		if(p_roles) p_roles[k] = Role;
		if(p_landlords) p_landlords[k] = Obs.m_LandlordSeat;
		if(p_belief_target)
			FillBeliefTargetV3(Env.m_Session, Seat, Role, p_belief_target + static_cast<size_t>(k) * V3_BELIEF_DIM);
		if(p_x_dz)
			FillDZState(Obs, p_x_dz + static_cast<size_t>(k) * DZ_STATE_DIM, Role);
		if(p_oracle || p_camp_plays_gap)
		{
			float aTmpOracle[V3_ORACLE_DIM];
			float *pOra = p_oracle ? (p_oracle + static_cast<size_t>(k) * V3_ORACLE_DIM) : aTmpOracle;
			FillOracleV3(Env.m_Session, Role, pOra, p_camp_plays_gap ? &p_camp_plays_gap[k] : nullptr);
		}
		BuildActions(Env, Obs);
		aCounts[k] = static_cast<int>(Env.m_aActions.size());
	});

	// Prefix sum offsets sequentially.
	int Total = 0;
	for(int k = 0; k < count; k++)
	{
		if(p_act_offsets) p_act_offsets[k] = Total;
		if(p_act_counts) p_act_counts[k] = aCounts[k];
		Total += aCounts[k];
	}
	if(Total > max_total_actions)
		return -20;

	// Pass 2 (parallel): copy flat action arrays into contiguous output buffers.
	if(p_actions_v3 || p_actions_dz)
	{
		ParallelFor(count, std::max(1, num_threads), [&](int k) {
			const int Idx = p_env_indices[k];
			const int N = aCounts[k];
			if(N <= 0 || Idx < 0 || Idx >= PoolSize)
				return;
			const SEnv &Env = *pPool->m_aEnvs[Idx];
			const int Off = p_act_offsets ? p_act_offsets[k] : 0;
			for(int a = 0; a < N; a++)
			{
				if(p_actions_v3)
					std::memcpy(p_actions_v3 + static_cast<size_t>(Off + a) * V3_ACTION_DIM,
						Env.m_aActions[a].m_aV3, sizeof(float) * V3_ACTION_DIM);
				if(p_actions_dz)
					std::memcpy(p_actions_dz + static_cast<size_t>(Off + a) * ACTION_DZ_DIM,
						Env.m_aActions[a].m_aDz, sizeof(float) * ACTION_DZ_DIM);
			}
		});
	}
	return Total;
}

int sim_step_batch(void *handle, int count, const int *p_env_indices, const int *p_action_indices,
	int auto_double, int num_threads,
	int *p_done, int *p_landlord_won, int *p_landlord_delta, int *p_bomb_count, int *p_spring, int *p_seat_deltas)
{
	SPool *pPool = static_cast<SPool *>(handle);
	if(!pPool || count <= 0 || !p_env_indices || !p_action_indices)
		return -10;
	const int PoolSize = static_cast<int>(pPool->m_aEnvs.size());
	int FirstErr = 0;
	ParallelFor(count, std::max(1, num_threads), [&](int k) {
		const int Idx = p_env_indices[k];
		if(Idx < 0 || Idx >= PoolSize)
			return;
		SEnv &Env = *pPool->m_aEnvs[Idx];
		if(!Env.m_Active || Env.m_Session.State() != ESessionState::PLAYING)
			return;
		const int Seat = Env.m_Session.ActingSeat();
		const CBotObservation Obs = ObservationFromSession(Env.m_Session, Seat);
		BuildActions(Env, Obs);
		const int ActIdx = p_action_indices[k];
		if(ActIdx < 0 || ActIdx >= static_cast<int>(Env.m_aActions.size()))
		{
			FirstErr = -13;
			return;
		}
		if(auto_double && Obs.m_CanDouble && Seat != Obs.m_LandlordSeat)
		{
			const int Str = HandStrength(Obs.m_Hand);
			if(Str >= 26)
				Env.m_Session.Double(Seat);
		}
		const SActionEntry &Entry = Env.m_aActions[ActIdx];
		char aError[128] = "";
		bool Applied = Entry.m_Pass ? Env.m_Session.Pass(Seat, aError, sizeof(aError)) :
									  Env.m_Session.Play(Seat, Entry.m_Cards, aError, sizeof(aError));
		if(!Applied)
		{
			FirstErr = -14;
			return;
		}
		Env.InvalidateCache();
		if(Env.m_Session.State() == ESessionState::SETTLING)
		{
			Env.m_Done = true;
			const CSettleResult &Settle = Env.m_Session.SettleResult();
			Env.m_LandlordWon = Settle.m_LandlordWon ? 1 : 0;
			Env.m_LandlordDelta = Settle.m_aDelta[Env.m_Session.LandlordSeat()];
			Env.m_BombCount = Env.m_Session.BombCount();
			Env.m_SpringFlag = (Settle.m_Spring || Settle.m_AntiSpring) ? 1 : 0;
			for(int S = 0; S < 3; S++)
				Env.m_aSeatDelta[S] = Settle.m_aDelta[S];
		}
		if(p_done) p_done[k] = Env.m_Done ? 1 : 0;
		if(p_landlord_won) p_landlord_won[k] = Env.m_LandlordWon;
		if(p_landlord_delta) p_landlord_delta[k] = Env.m_LandlordDelta;
		if(p_bomb_count) p_bomb_count[k] = Env.m_BombCount;
		if(p_spring) p_spring[k] = Env.m_SpringFlag;
		if(p_seat_deltas)
		{
			p_seat_deltas[k * 3 + 0] = Env.m_aSeatDelta[0];
			p_seat_deltas[k * 3 + 1] = Env.m_aSeatDelta[1];
			p_seat_deltas[k * 3 + 2] = Env.m_aSeatDelta[2];
		}
	});
	return FirstErr;
}

int sim_load_cpp_model(const char *p_path)
{
	if(!p_path || p_path[0] == '\0')
	{
		SetGlobalExpertModel(nullptr);
		return 0;
	}
	std::string Err;
	auto pModel = LoadExpertModelFromFile(p_path, &Err);
	if(!pModel)
		return -1;
	SetGlobalExpertModel(std::move(pModel));
	return 0;
}

int sim_bot_action_batch(void *handle, int count, const int *p_env_indices, int bot_level,
	const uint64_t *p_seeds, int num_threads, int *p_out_actions)
{
	SPool *pPool = static_cast<SPool *>(handle);
	if(!pPool || count <= 0 || !p_env_indices || !p_seeds || !p_out_actions)
		return -10;
	const int PoolSize = static_cast<int>(pPool->m_aEnvs.size());
	const EBotLevel Level = static_cast<EBotLevel>(std::max(0, std::min(2, bot_level)));
	const CBotSearchSettings Settings = ProductSettings();
	ParallelFor(count, std::max(1, num_threads), [&](int k) {
		const int Idx = p_env_indices[k];
		if(Idx < 0 || Idx >= PoolSize)
		{
			p_out_actions[k] = -10;
			return;
		}
		SEnv &Env = *pPool->m_aEnvs[Idx];
		if(!Env.m_Active || Env.m_Session.State() != ESessionState::PLAYING)
		{
			p_out_actions[k] = -11;
			return;
		}
		const int Seat = Env.m_Session.ActingSeat();
		const CBotObservation Obs = ObservationFromSession(Env.m_Session, Seat);
		BuildActions(Env, Obs);
		const CBotDecision Decision = ChooseBotAction(Obs, Level, Settings, p_seeds[k]);
		p_out_actions[k] = FindActionIndex(Env, Decision.m_Action);
	});
	return 0;
}
} // extern "C"
