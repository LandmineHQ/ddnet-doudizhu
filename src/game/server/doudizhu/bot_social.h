#ifndef GAME_SERVER_DOUDIZHU_BOT_SOCIAL_H
#define GAME_SERVER_DOUDIZHU_BOT_SOCIAL_H

#include "bot.h"
#include "bot_nn.h"
#include "interaction.h"
#include "session.h"

#include <generated/protocol.h>

#include <cstdint>
#include <vector>

namespace doudizhu
{
enum class EBotSocialEventKind : uint8_t
{
	EMOTICON = 0,
	THROW_ITEM,
};

struct CBotSocialEvent
{
	EBotSocialEventKind m_Kind = EBotSocialEventKind::EMOTICON;
	int m_BotSeat = -1;
	// EMOTICON payload (EMOTICON_* / EMOTE_*).
	int m_Emoticon = -1;
	int m_EyeEmote = EMOTE_NORMAL;
	// THROW_ITEM payload.
	EItemKind m_Item = EItemKind::EGG;
	EItemTargetKind m_TargetKind = EItemTargetKind::NONE;
	int m_TargetSeat = -1;
	int m_TargetClientId = -1;
	int m_TargetSpectatorSlot = -1;
	int m_DueTick = 0;
};

// Public-information-only social reaction controller for pure AI seats
// (normal bots and handoff seats; never delegated human seats). Tracks each
// bot's public win-probability / EV trajectory and tactical plan disruptions
// to trigger rate-limited egg/tomato throws, active bubble emoticons, and eye
// emotes.
class CBotSocialController
{
public:
	static constexpr int MAX_THROWS_PER_HAND = 3;
	static constexpr int THROW_COOLDOWN_TICKS = 400; // 8.0s at 50 Hz
	static constexpr int GLOBAL_THROW_COOLDOWN_TICKS = 100; // 2.0s across all bots
	static constexpr int EMOTE_COOLDOWN_TICKS = 200; // 4.0s at 50 Hz
	static constexpr int URGENT_EMOTE_COOLDOWN_TICKS = 60; // 1.2s for bombs/hits/settlement
	static constexpr int EYE_EMOTE_DURATION_TICKS = 150; // 3.0s at 50 Hz
	static constexpr int REACTION_DELAY_MIN_TICKS = 18; // 0.36s
	static constexpr int REACTION_DELAY_MAX_TICKS = 45; // 0.90s

	CBotSocialController();

	void Reset(uint64_t Seed = 0x50C1A12026ULL);
	void ResetHand(uint64_t Seed);
	void ClearSeat(int Seat);

	// Observes one newly applied public action and schedules delayed social
	// reactions for any pure AI seat affected by it. Reads strictly from
	// `Record` and each bot's own public `CBotObservation`.
	void OnActionObserved(const CActionRecord &Record, const CBotObservation aBotObs[MAX_SEATS],
		const bool aIsPureBot[MAX_SEATS], const EBotLevel aLevels[MAX_SEATS], int SeatCount,
		int NowTick, const CBotNeuralModel *pModel);

	// Schedules win/loss emoticon & eye-emote reactions when a hand settles.
	void OnHandSettled(const CSettleResult &Result, const bool aIsPureBot[MAX_SEATS],
		const EBotLevel aLevels[MAX_SEATS], int SeatCount, int NowTick);

	// Reacts when a pure AI seat is hit by a thrown egg or tomato (from either
	// a seated player, a spectator, or another bot). Bot-to-bot hits trigger
	// only emotes (no retaliation) to guarantee zero ping-pong loops.
	void OnBotHitByItem(int BotSeat, EBotLevel BotLevel, EItemKind Item,
		EItemTargetKind ThrowerKind, int ThrowerSeat, int ThrowerClientId, int ThrowerSpectatorSlot,
		bool FromIsBot, int NowTick);

	// Pops all scheduled events whose `m_DueTick <= NowTick` into `Out`.
	void DrainDueEvents(int NowTick, std::vector<CBotSocialEvent> &Out);

	// Current eye emote for a pure AI seat (EMOTE_NORMAL once expired).
	int EyeEmote(int Seat, int NowTick) const;

	// Inspection helpers for unit tests.
	int ThrowsUsed(int Seat) const;
	size_t PendingCount() const { return m_vPending.size(); }

private:
	struct SSeatMood
	{
		bool m_HasBaseline = false;
		double m_LastWp = 0.5;
		double m_LastEv = 0.0;
		int m_ThrowsUsed = 0;
		int m_LastThrowTick = -100000;
		int m_LastEmoteTick = -100000;
		int m_EyeEmote = EMOTE_NORMAL;
		int m_EyeEmoteUntilTick = -1;
	};

	uint32_t NextRandom();
	int RandomDelay();
	bool Chance(int Percent);
	bool HasPendingKind(int Seat, EBotSocialEventKind Kind) const;
	bool CanThrow(int Seat, int NowTick) const;
	bool CanEmote(int Seat, int NowTick, bool Urgent) const;
	void SetEyeEmote(int Seat, int EyeEmote, int NowTick, int ExtraDelay = 0);
	bool ScheduleEmote(int Seat, int Emoticon, int EyeEmote, int NowTick, bool Urgent);
	bool ScheduleThrow(int Seat, EItemKind Item, EItemTargetKind TargetKind, int TargetSeat,
		int TargetClientId, int TargetSpectatorSlot, int NowTick);

	static void EvaluateSeatPublicValue(const CBotObservation &Obs, const CBotNeuralModel *pModel,
		double *pOutWp, double *pOutEv);
	static int CountNonBombReplies(const CCardList &Hand, const CPlay &Prev);

	uint64_t m_RngState = 0x50C1A12026ULL;
	SSeatMood m_aMood[MAX_SEATS];
	std::vector<CBotSocialEvent> m_vPending;
	int m_LastGlobalThrowTick = -100000;
	// Public action-stream tracking (updated strictly from CActionRecord).
	int m_PrevLastPlaySeat = -1;
	CPlay m_PrevLastPlay;
	int m_ConsecutivePasses = 0;
	int m_PrevLandlordCandidate = -1;
	int m_PrevHighestBid = 0;
};

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_BOT_SOCIAL_H
