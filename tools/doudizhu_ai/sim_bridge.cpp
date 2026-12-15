#include <game/server/doudizhu/bot.h>
#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/rules.h>
#include <game/server/doudizhu/session.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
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
	CCardList m_Cards;
	std::array<uint8_t, 15> m_aCounts{};
	float m_aDz[54] = {};
	float m_aExt[ACTION_EXT_DIM] = {};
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

	const CPlay Previous = Observation.m_RoundOpen ? CPlay() : Observation.m_LastPlay;
	const std::vector<CPlay> Responses = LegalResponses(Observation.m_Hand, Previous);
	for(const CPlay &Play : Responses)
	{
		SActionEntry Entry;
		Entry.m_Pass = false;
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
