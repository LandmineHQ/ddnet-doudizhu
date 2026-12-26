#include "bot_social.h"

#include <algorithm>
#include <cmath>

namespace doudizhu
{
namespace
{
uint64_t SplitMix64Social(uint64_t &State)
{
	uint64_t Z = (State += 0x9E3779B97F4A7C15ULL);
	Z = (Z ^ (Z >> 30)) * 0xBF58476D1CE4E5B9ULL;
	Z = (Z ^ (Z >> 27)) * 0x94D049BB133111EBULL;
	return Z ^ (Z >> 31);
}

int PickEmoticon(uint32_t Rng, int A, int B, int C = -1)
{
	if(C >= 0)
	{
		const uint32_t Choice = Rng % 3;
		return Choice == 0 ? A : (Choice == 1 ? B : C);
	}
	return (Rng & 1u) == 0 ? A : B;
}

bool IsPlayBomb(const CPlay &Play)
{
	return Play.m_Combination == COMBO_BOMB;
}

bool IsPlayRocket(const CPlay &Play)
{
	return Play.m_Combination == COMBO_ROCKET;
}
} // namespace

CBotSocialController::CBotSocialController()
{
	Reset();
}

void CBotSocialController::Reset(uint64_t Seed)
{
	m_RngState = Seed != 0 ? Seed : 0x50C1A12026ULL;
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
		m_aMood[Seat] = SSeatMood{};
	m_vPending.clear();
	m_LastGlobalThrowTick = -100000;
	m_PrevLastPlaySeat = -1;
	m_PrevLastPlay = CPlay();
	m_ConsecutivePasses = 0;
	m_PrevLandlordCandidate = -1;
	m_PrevHighestBid = 0;
}

void CBotSocialController::ResetHand(uint64_t Seed)
{
	if(Seed != 0)
		m_RngState ^= Seed * 0x9E3779B97F4A7C15ULL;
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_aMood[Seat].m_HasBaseline = false;
		m_aMood[Seat].m_LastWp = 0.5;
		m_aMood[Seat].m_LastEv = 0.0;
		m_aMood[Seat].m_ThrowsUsed = 0;
		m_aMood[Seat].m_LastThrowTick = -100000;
		m_aMood[Seat].m_LastEmoteTick = -100000;
		m_aMood[Seat].m_EyeEmote = EMOTE_NORMAL;
		m_aMood[Seat].m_EyeEmoteUntilTick = -1;
	}
	m_vPending.clear();
	m_LastGlobalThrowTick = -100000;
	m_PrevLastPlaySeat = -1;
	m_PrevLastPlay = CPlay();
	m_ConsecutivePasses = 0;
	m_PrevLandlordCandidate = -1;
	m_PrevHighestBid = 0;
}

void CBotSocialController::ClearSeat(int Seat)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	m_aMood[Seat] = SSeatMood{};
	m_vPending.erase(
		std::remove_if(m_vPending.begin(), m_vPending.end(),
			[Seat](const CBotSocialEvent &Ev) { return Ev.m_BotSeat == Seat; }),
		m_vPending.end());
}

uint32_t CBotSocialController::NextRandom()
{
	return static_cast<uint32_t>(SplitMix64Social(m_RngState) >> 32);
}

int CBotSocialController::RandomDelay()
{
	const int Span = REACTION_DELAY_MAX_TICKS - REACTION_DELAY_MIN_TICKS + 1;
	return REACTION_DELAY_MIN_TICKS + static_cast<int>(NextRandom() % static_cast<uint32_t>(Span));
}

bool CBotSocialController::Chance(int Percent)
{
	if(Percent <= 0)
		return false;
	if(Percent >= 100)
		return true;
	return static_cast<int>(NextRandom() % 100u) < Percent;
}

bool CBotSocialController::HasPendingKind(int Seat, EBotSocialEventKind Kind) const
{
	for(const CBotSocialEvent &Ev : m_vPending)
	{
		if(Ev.m_BotSeat == Seat && Ev.m_Kind == Kind)
			return true;
	}
	return false;
}

bool CBotSocialController::CanThrow(int Seat, int NowTick) const
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return false;
	const SSeatMood &Mood = m_aMood[Seat];
	if(Mood.m_ThrowsUsed >= MAX_THROWS_PER_HAND)
		return false;
	if(NowTick - Mood.m_LastThrowTick < THROW_COOLDOWN_TICKS)
		return false;
	if(NowTick - m_LastGlobalThrowTick < GLOBAL_THROW_COOLDOWN_TICKS)
		return false;
	return !HasPendingKind(Seat, EBotSocialEventKind::THROW_ITEM);
}

bool CBotSocialController::CanEmote(int Seat, int NowTick, bool Urgent) const
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return false;
	const int Cooldown = Urgent ? URGENT_EMOTE_COOLDOWN_TICKS : EMOTE_COOLDOWN_TICKS;
	if(NowTick - m_aMood[Seat].m_LastEmoteTick < Cooldown)
		return false;
	return !HasPendingKind(Seat, EBotSocialEventKind::EMOTICON);
}

void CBotSocialController::SetEyeEmote(int Seat, int EyeEmote, int NowTick, int ExtraDelay)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	m_aMood[Seat].m_EyeEmote = EyeEmote;
	m_aMood[Seat].m_EyeEmoteUntilTick = NowTick + ExtraDelay + EYE_EMOTE_DURATION_TICKS;
}

bool CBotSocialController::ScheduleEmote(int Seat, int Emoticon, int EyeEmote, int NowTick, bool Urgent)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return false;
	const int Delay = RandomDelay();
	SetEyeEmote(Seat, EyeEmote, NowTick, Delay);
	if(Emoticon < 0 || !CanEmote(Seat, NowTick, Urgent))
		return false;

	CBotSocialEvent Ev;
	Ev.m_Kind = EBotSocialEventKind::EMOTICON;
	Ev.m_BotSeat = Seat;
	Ev.m_Emoticon = Emoticon;
	Ev.m_EyeEmote = EyeEmote;
	Ev.m_DueTick = NowTick + Delay;
	m_vPending.push_back(Ev);
	m_aMood[Seat].m_LastEmoteTick = Ev.m_DueTick;
	return true;
}

bool CBotSocialController::ScheduleThrow(int Seat, EItemKind Item, EItemTargetKind TargetKind,
	int TargetSeat, int TargetClientId, int TargetSpectatorSlot, int NowTick)
{
	if(!CanThrow(Seat, NowTick))
		return false;
	if(TargetKind == EItemTargetKind::SEAT && (TargetSeat < 0 || TargetSeat == Seat))
		return false;
	if(TargetKind == EItemTargetKind::SPECTATOR && TargetClientId < 0)
		return false;
	if(TargetKind == EItemTargetKind::NONE)
		return false;

	CBotSocialEvent Ev;
	Ev.m_Kind = EBotSocialEventKind::THROW_ITEM;
	Ev.m_BotSeat = Seat;
	Ev.m_Item = Item;
	Ev.m_TargetKind = TargetKind;
	Ev.m_TargetSeat = TargetSeat;
	Ev.m_TargetClientId = TargetClientId;
	Ev.m_TargetSpectatorSlot = TargetSpectatorSlot;
	Ev.m_DueTick = NowTick + RandomDelay();
	m_vPending.push_back(Ev);

	m_aMood[Seat].m_ThrowsUsed++;
	m_aMood[Seat].m_LastThrowTick = Ev.m_DueTick;
	m_LastGlobalThrowTick = Ev.m_DueTick;
	return true;
}

int CBotSocialController::CountNonBombReplies(const CCardList &Hand, const CPlay &Prev)
{
	if(!Prev.IsValid())
		return static_cast<int>(Hand.size());
	const std::vector<CPlay> Plays = LegalResponses(Hand, Prev);
	int NonBomb = 0;
	for(const CPlay &Play : Plays)
	{
		if(!IsPlayBomb(Play) && !IsPlayRocket(Play))
			NonBomb++;
	}
	return NonBomb;
}

void CBotSocialController::EvaluateSeatPublicValue(const CBotObservation &Obs, const CBotNeuralModel *pModel,
	double *pOutWp, double *pOutEv)
{
	if(pModel != nullptr && pModel->EvaluatePublicStateValue(Obs, pOutWp, pOutEv))
		return;

	// Lightweight public-only fallback when no neural binary is loaded.
	if(Obs.m_State == ESessionState::PLAYING && Obs.m_LandlordSeat >= 0 &&
		Obs.m_Seat >= 0 && Obs.m_Seat < Obs.m_SeatCount)
	{
		const bool IsLandlord = Obs.m_Seat == Obs.m_LandlordSeat;
		int AllyMinCards = static_cast<int>(Obs.m_Hand.size());
		int OppMinCards = 20;
		for(int S = 0; S < Obs.m_SeatCount; S++)
		{
			if(S == Obs.m_Seat)
				continue;
			const bool SameCamp = (S == Obs.m_LandlordSeat) == IsLandlord;
			if(SameCamp)
				AllyMinCards = std::min(AllyMinCards, Obs.m_aHandCounts[S]);
			else
				OppMinCards = std::min(OppMinCards, Obs.m_aHandCounts[S]);
		}
		if(AllyMinCards <= 0)
		{
			*pOutWp = 1.0;
			*pOutEv = IsLandlord ? 2.0 : 1.0;
			return;
		}
		if(OppMinCards <= 0)
		{
			*pOutWp = 0.0;
			*pOutEv = IsLandlord ? -2.0 : -1.0;
			return;
		}
		const double Diff = static_cast<double>(OppMinCards - AllyMinCards) / 6.0;
		const double Wp = 1.0 / (1.0 + std::exp(-Diff));
		*pOutWp = std::clamp(Wp, 0.05, 0.95);
		*pOutEv = (2.0 * (*pOutWp) - 1.0) * (IsLandlord ? 2.0 : 1.0);
		return;
	}

	*pOutWp = 0.5;
	*pOutEv = 0.0;
}

void CBotSocialController::OnActionObserved(const CActionRecord &Record, const CBotObservation aBotObs[MAX_SEATS],
	const bool aIsPureBot[MAX_SEATS], const EBotLevel aLevels[MAX_SEATS], int SeatCount,
	int NowTick, const CBotNeuralModel *pModel)
{
	if(SeatCount <= 0 || SeatCount > MAX_SEATS)
		return;
	if(Record.m_Seat < 0 || Record.m_Seat >= SeatCount)
		return;

	const int ActorSeat = Record.m_Seat;
	CPlay RecordPlay;
	if(Record.m_Type == EActionType::PLAY)
		RecordPlay = EvaluatePlay(Record.m_Cards);

	const int PrevLastPlaySeat = m_PrevLastPlaySeat;
	const CPlay PrevLastPlay = m_PrevLastPlay;
	const int PrevLandlordCandidate = m_PrevLandlordCandidate;
	const int PrevHighestBid = m_PrevHighestBid;

	for(int BotSeat = 0; BotSeat < SeatCount; BotSeat++)
	{
		if(!aIsPureBot[BotSeat])
			continue;
		const CBotObservation &Obs = aBotObs[BotSeat];
		if(Obs.m_Seat != BotSeat)
			continue;

		SSeatMood &Mood = m_aMood[BotSeat];
		const EBotLevel Level = aLevels[BotSeat];

		double NewWp = Mood.m_LastWp;
		double NewEv = Mood.m_LastEv;
		double DeltaWp = 0.0;
		double DeltaEv = 0.0;
		const bool TrackValue = (Obs.m_State == ESessionState::PLAYING && Obs.m_LandlordSeat >= 0) ||
			Obs.m_State == ESessionState::BIDDING || Obs.m_State == ESessionState::ROBBING ||
			Obs.m_State == ESessionState::REVEAL;
		if(TrackValue)
		{
			EvaluateSeatPublicValue(Obs, pModel, &NewWp, &NewEv);
			if(Mood.m_HasBaseline)
			{
				DeltaWp = NewWp - Mood.m_LastWp;
				DeltaEv = NewEv - Mood.m_LastEv;
			}
			Mood.m_LastWp = NewWp;
			Mood.m_LastEv = NewEv;
			Mood.m_HasBaseline = true;
		}

		const int LandlordSeat = Obs.m_LandlordSeat;
		const bool HasCamp = LandlordSeat >= 0 && LandlordSeat < SeatCount;
		const bool SameCamp = HasCamp && ((ActorSeat == LandlordSeat) == (BotSeat == LandlordSeat));
		const int MyCards = static_cast<int>(Obs.m_Hand.size());
		const int ActorCardsAfter = Obs.m_aHandCounts[ActorSeat];

		// 1. Bot's own expressive actions (emoticons & eye emotes only, never throw at self).
		if(ActorSeat == BotSeat)
		{
			if(Record.m_Type == EActionType::PLAY)
			{
				if(IsPlayRocket(RecordPlay) || IsPlayBomb(RecordPlay))
				{
					const int Emo = Level == EBotLevel::BASIC ?
						PickEmoticon(NextRandom(), EMOTICON_EXCLAMATION, EMOTICON_ZOMG) :
						PickEmoticon(NextRandom(), EMOTICON_DEVILTEE, EMOTICON_EXCLAMATION);
					ScheduleEmote(BotSeat, Emo, EMOTE_HAPPY, NowTick, true);
				}
				else if(MyCards > 0 && MyCards <= 2)
				{
					const int Emo = Level == EBotLevel::EXPERT ?
						PickEmoticon(NextRandom(), EMOTICON_DEVILTEE, EMOTICON_MUSIC) :
						PickEmoticon(NextRandom(), EMOTICON_MUSIC, EMOTICON_HEARTS);
					ScheduleEmote(BotSeat, Emo, EMOTE_HAPPY, NowTick, false);
				}
			}
			else if(Record.m_Type == EActionType::PASS && PrevLastPlaySeat >= 0 && PrevLastPlaySeat != BotSeat)
			{
				const bool OppLed = HasCamp && ((PrevLastPlaySeat == LandlordSeat) != (BotSeat == LandlordSeat));
				if(OppLed && Obs.m_aHandCounts[PrevLastPlaySeat] <= 5 && Chance(55))
				{
					const int Emo = PickEmoticon(NextRandom(), EMOTICON_DROP, EMOTICON_DOTDOT, EMOTICON_SORRY);
					ScheduleEmote(BotSeat, Emo, EMOTE_PAIN, NowTick, false);
				}
			}
			else if(Record.m_Type == EActionType::REVEAL ||
				(Record.m_Type == EActionType::DOUBLE && Record.m_Value != 0) ||
				Record.m_Type == EActionType::ROB ||
				(Record.m_Type == EActionType::BID && Record.m_Value >= 3))
			{
				const int Emo = Level == EBotLevel::EXPERT ?
					PickEmoticon(NextRandom(), EMOTICON_DEVILTEE, EMOTICON_MUSIC) :
					PickEmoticon(NextRandom(), EMOTICON_EXCLAMATION, EMOTICON_MUSIC);
				ScheduleEmote(BotSeat, Emo, EMOTE_HAPPY, NowTick, false);
			}
			continue;
		}

		// 2. Pre-play interference: another seat robs my landlord bid, reveals, or doubles me.
		if(Record.m_Type == EActionType::ROB)
		{
			if(PrevLandlordCandidate == BotSeat)
			{
				const EItemKind Item = PrevHighestBid >= 3 ? EItemKind::TOMATO : EItemKind::EGG;
				ScheduleThrow(BotSeat, Item, EItemTargetKind::SEAT, ActorSeat, -1, -1, NowTick);
				const int Emo = PickEmoticon(NextRandom(), EMOTICON_WTF, EMOTICON_DEVILTEE, EMOTICON_QUESTION);
				ScheduleEmote(BotSeat, Emo, EMOTE_ANGRY, NowTick, true);
			}
			continue;
		}
		if(Record.m_Type == EActionType::REVEAL)
		{
			if(Chance(65))
				ScheduleThrow(BotSeat, EItemKind::EGG, EItemTargetKind::SEAT, ActorSeat, -1, -1, NowTick);
			const int Emo = PickEmoticon(NextRandom(), EMOTICON_EYES, EMOTICON_ZOMG);
			ScheduleEmote(BotSeat, Emo, EMOTE_SURPRISE, NowTick, false);
			continue;
		}
		if(Record.m_Type == EActionType::DOUBLE && Record.m_Value != 0)
		{
			if(HasCamp && BotSeat == LandlordSeat)
			{
				if(NewWp < 0.50 || Chance(45))
					ScheduleThrow(BotSeat, EItemKind::EGG, EItemTargetKind::SEAT, ActorSeat, -1, -1, NowTick);
				const int Emo = Level == EBotLevel::EXPERT ?
					PickEmoticon(NextRandom(), EMOTICON_DEVILTEE, EMOTICON_EYES) :
					PickEmoticon(NextRandom(), EMOTICON_EYES, EMOTICON_EXCLAMATION);
				ScheduleEmote(BotSeat, Emo, EMOTE_ANGRY, NowTick, false);
			}
			continue;
		}

		if(!HasCamp || Obs.m_State != ESessionState::PLAYING)
			continue;

		// 3. Teammate decisions (Farmer <-> Farmer).
		if(SameCamp)
		{
			const bool BombedMyLead = Record.m_Type == EActionType::PLAY && PrevLastPlaySeat == BotSeat &&
				(IsPlayBomb(RecordPlay) || IsPlayRocket(RecordPlay));
			const bool OvertookMyLead = Record.m_Type == EActionType::PLAY && PrevLastPlaySeat == BotSeat &&
				ActorCardsAfter >= 4 && !BombedMyLead;
			const int NonBombRepliesOnPrev = (Record.m_Type == EActionType::PASS && PrevLastPlaySeat == LandlordSeat) ?
				CountNonBombReplies(Obs.m_Hand, PrevLastPlay) :
				1;
			const bool PassedOnDangerLandlord = Record.m_Type == EActionType::PASS &&
				PrevLastPlaySeat == LandlordSeat && Obs.m_aHandCounts[LandlordSeat] <= 2 &&
				NonBombRepliesOnPrev == 0;

			// Expert bots react slightly faster to teammate blunders.
			const double SevereWpThresh = Level == EBotLevel::EXPERT ? -0.18 : -0.22;
			const double ModWpThresh = Level == EBotLevel::EXPERT ? -0.09 : -0.11;

			const bool SevereBlunder = BombedMyLead || PassedOnDangerLandlord ||
				(Mood.m_HasBaseline && (DeltaWp <= SevereWpThresh || DeltaEv <= -0.85));
			const bool ModerateBlunder = OvertookMyLead ||
				(Mood.m_HasBaseline && (DeltaWp <= ModWpThresh || DeltaEv <= -0.45));

			if(SevereBlunder)
			{
				ScheduleThrow(BotSeat, EItemKind::TOMATO, EItemTargetKind::SEAT, ActorSeat, -1, -1, NowTick);
				const int Emo = PickEmoticon(NextRandom(), EMOTICON_WTF, EMOTICON_QUESTION, EMOTICON_SPLATTEE);
				ScheduleEmote(BotSeat, Emo, EMOTE_ANGRY, NowTick, true);
			}
			else if(ModerateBlunder)
			{
				ScheduleThrow(BotSeat, EItemKind::EGG, EItemTargetKind::SEAT, ActorSeat, -1, -1, NowTick);
				const int Emo = PickEmoticon(NextRandom(), EMOTICON_QUESTION, EMOTICON_DOTDOT, EMOTICON_DROP);
				ScheduleEmote(BotSeat, Emo, EMOTE_PAIN, NowTick, false);
			}
			else if(Record.m_Type == EActionType::PLAY &&
				(IsPlayBomb(RecordPlay) || IsPlayRocket(RecordPlay) || ActorCardsAfter <= 2 ||
					(Mood.m_HasBaseline && DeltaWp >= 0.12)))
			{
				const int Emo = PickEmoticon(NextRandom(), EMOTICON_HEARTS, EMOTICON_MUSIC);
				ScheduleEmote(BotSeat, Emo, EMOTE_HAPPY, NowTick, false);
			}
			continue;
		}

		// 4. Opponent interference (Landlord <-> Farmer).
		if(Record.m_Type == EActionType::PLAY)
		{
			const bool OppBombOrRocket = IsPlayBomb(RecordPlay) || IsPlayRocket(RecordPlay);
			const int NonBombReplies = CountNonBombReplies(Obs.m_Hand, RecordPlay);
			const bool BlockedMyLead = PrevLastPlaySeat == BotSeat && NonBombReplies == 0;

			const bool SevereHit = (OppBombOrRocket && (IsPlayRocket(RecordPlay) || PrevLastPlaySeat == BotSeat || DeltaWp <= -0.14)) ||
				(BlockedMyLead && (MyCards <= 4 || DeltaWp <= -0.16)) ||
				DeltaWp <= -0.22 || DeltaEv <= -0.95;
			const bool ModerateHit = OppBombOrRocket || BlockedMyLead || DeltaWp <= -0.12 || DeltaEv <= -0.50;

			if(SevereHit)
			{
				ScheduleThrow(BotSeat, EItemKind::TOMATO, EItemTargetKind::SEAT, ActorSeat, -1, -1, NowTick);
				const int Emo = OppBombOrRocket ?
					PickEmoticon(NextRandom(), EMOTICON_ZOMG, EMOTICON_SPLATTEE, EMOTICON_WTF) :
					PickEmoticon(NextRandom(), EMOTICON_WTF, EMOTICON_DROP, EMOTICON_SPLATTEE);
				ScheduleEmote(BotSeat, Emo, OppBombOrRocket ? EMOTE_SURPRISE : EMOTE_ANGRY, NowTick, true);
			}
			else if(ModerateHit)
			{
				ScheduleThrow(BotSeat, EItemKind::EGG, EItemTargetKind::SEAT, ActorSeat, -1, -1, NowTick);
				const int Emo = PickEmoticon(NextRandom(), EMOTICON_DROP, EMOTICON_DOTDOT, EMOTICON_WTF);
				ScheduleEmote(BotSeat, Emo, EMOTE_PAIN, NowTick, false);
			}
			else if(ActorCardsAfter > 0 && ActorCardsAfter <= 2)
			{
				const int Emo = PickEmoticon(NextRandom(), EMOTICON_EXCLAMATION, EMOTICON_EYES);
				ScheduleEmote(BotSeat, Emo, EMOTE_SURPRISE, NowTick, false);
			}
		}
	}

	// Advance public action stream state after processing all affected bots.
	if(Record.m_Type == EActionType::BID && Record.m_Value > m_PrevHighestBid)
	{
		m_PrevHighestBid = Record.m_Value;
		m_PrevLandlordCandidate = Record.m_Seat;
	}
	else if(Record.m_Type == EActionType::ROB)
	{
		m_PrevLandlordCandidate = Record.m_Seat;
	}
	else if(Record.m_Type == EActionType::PLAY && RecordPlay.IsValid())
	{
		m_PrevLastPlaySeat = Record.m_Seat;
		m_PrevLastPlay = RecordPlay;
		m_ConsecutivePasses = 0;
	}
	else if(Record.m_Type == EActionType::PASS)
	{
		m_ConsecutivePasses++;
		if(m_ConsecutivePasses >= SeatCount - 1)
		{
			m_PrevLastPlaySeat = -1;
			m_PrevLastPlay = CPlay();
			m_ConsecutivePasses = 0;
		}
	}
}

void CBotSocialController::OnHandSettled(const CSettleResult &Result, const bool aIsPureBot[MAX_SEATS],
	const EBotLevel aLevels[MAX_SEATS], int SeatCount, int NowTick)
{
	if(!Result.m_Valid || SeatCount <= 0 || SeatCount > MAX_SEATS)
		return;
	const bool SpecialSweep = Result.m_Spring || Result.m_AntiSpring;
	for(int Seat = 0; Seat < SeatCount; Seat++)
	{
		if(!aIsPureBot[Seat])
			continue;
		const bool Won = SeatWonSettlement(Result, Seat);
		if(Won)
		{
			const int Emo = SpecialSweep ?
				EMOTICON_DEVILTEE :
				(aLevels[Seat] == EBotLevel::EXPERT ?
					PickEmoticon(NextRandom(), EMOTICON_DEVILTEE, EMOTICON_MUSIC, EMOTICON_HEARTS) :
					PickEmoticon(NextRandom(), EMOTICON_HEARTS, EMOTICON_MUSIC));
			ScheduleEmote(Seat, Emo, EMOTE_HAPPY, NowTick, true);
		}
		else
		{
			const int Emo = SpecialSweep ?
				PickEmoticon(NextRandom(), EMOTICON_SPLATTEE, EMOTICON_GHOST) :
				PickEmoticon(NextRandom(), EMOTICON_OOP, EMOTICON_GHOST, EMOTICON_DROP);
			ScheduleEmote(Seat, Emo, EMOTE_PAIN, NowTick, true);
		}
	}
}

void CBotSocialController::OnBotHitByItem(int BotSeat, EBotLevel BotLevel, EItemKind Item,
	EItemTargetKind ThrowerKind, int ThrowerSeat, int ThrowerClientId, int ThrowerSpectatorSlot,
	bool FromIsBot, int NowTick)
{
	if(BotSeat < 0 || BotSeat >= MAX_SEATS)
		return;
	const bool IsTomato = Item == EItemKind::TOMATO;
	const int Eye = IsTomato ? EMOTE_ANGRY : EMOTE_PAIN;
	const int Emo = IsTomato ?
		PickEmoticon(NextRandom(), EMOTICON_WTF, EMOTICON_SPLATTEE, EMOTICON_ZOMG) :
		PickEmoticon(NextRandom(), EMOTICON_OOP, EMOTICON_WTF, EMOTICON_DROP);
	// Immediately show hit expression on eyes + delayed bubble reaction.
	SetEyeEmote(BotSeat, Eye, NowTick, 0);
	ScheduleEmote(BotSeat, Emo, Eye, NowTick, true);

	// Never retaliate against another bot so bots can never ping-pong endlessly.
	if(FromIsBot || ThrowerKind == EItemTargetKind::NONE)
		return;

	int RetaliatePct = IsTomato ? 65 : 45;
	if(BotLevel == EBotLevel::EXPERT)
		RetaliatePct += 10;
	if(!Chance(RetaliatePct))
		return;

	const EItemKind ReplyItem = IsTomato ? EItemKind::TOMATO : (Chance(30) ? EItemKind::TOMATO : EItemKind::EGG);
	ScheduleThrow(BotSeat, ReplyItem, ThrowerKind, ThrowerSeat, ThrowerClientId, ThrowerSpectatorSlot, NowTick);
}

void CBotSocialController::DrainDueEvents(int NowTick, std::vector<CBotSocialEvent> &Out)
{
	Out.clear();
	size_t Write = 0;
	for(size_t Read = 0; Read < m_vPending.size(); Read++)
	{
		if(m_vPending[Read].m_DueTick <= NowTick)
			Out.push_back(m_vPending[Read]);
		else
			m_vPending[Write++] = m_vPending[Read];
	}
	m_vPending.resize(Write);
}

int CBotSocialController::EyeEmote(int Seat, int NowTick) const
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return EMOTE_NORMAL;
	if(NowTick <= m_aMood[Seat].m_EyeEmoteUntilTick)
		return m_aMood[Seat].m_EyeEmote;
	return EMOTE_NORMAL;
}

int CBotSocialController::ThrowsUsed(int Seat) const
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return 0;
	return m_aMood[Seat].m_ThrowsUsed;
}

} // namespace doudizhu
