#ifndef GAME_SERVER_DOUDIZHU_BOT_H
#define GAME_SERVER_DOUDIZHU_BOT_H

#include "session.h"

#include <cstdint>
#include <vector>

namespace doudizhu
{
// Pacing of a server driven seat.
//
// A bot must not act on the frame its turn begins: an instant answer reads as a
// glitch and gives the human no time to see which cards are on the table. The
// gate therefore holds every turn for a fixed number of ticks before the action
// is applied.
//
// One turn is identified by the acting seat, the phase and the tick the phase
// started at. Three fields are needed: in PLAYING the same seat comes up again
// after a trick, and the phase start tick is what `RestartDeadline` refreshes
// each turn, so the next turn of that seat waits again instead of reusing the
// window that already elapsed.
class CBotThinkGate
{
public:
	// Fifty ticks at the 50 Hz server tick rate is one second.
	static constexpr int THINK_TICKS = 50;

	// True when the seat has thought long enough to act. The first call for a
	// new turn starts the window and returns false.
	bool Ready(int Seat, ESessionState State, int StateStartTick, int SessionTick)
	{
		if(Seat < 0)
		{
			Reset();
			return false;
		}
		if(m_Seat != Seat || m_State != State || m_StateStartTick != StateStartTick)
		{
			m_Seat = Seat;
			m_State = State;
			m_StateStartTick = StateStartTick;
			m_StartTick = SessionTick;
			return false;
		}
		return SessionTick - m_StartTick >= THINK_TICKS;
	}

	// Remaining ticks of the current window, or 0 when the seat may act.
	int Remaining(int SessionTick) const
	{
		if(m_StartTick < 0)
			return THINK_TICKS;
		const int Elapsed = SessionTick - m_StartTick;
		return Elapsed >= THINK_TICKS ? 0 : THINK_TICKS - Elapsed;
	}

	void Reset()
	{
		m_Seat = -1;
		m_State = ESessionState::LOBBY;
		m_StateStartTick = -1;
		m_StartTick = -1;
	}

	int Seat() const { return m_Seat; }

private:
	int m_Seat = -1;
	ESessionState m_State = ESessionState::LOBBY;
	int m_StateStartTick = -1;
	int m_StartTick = -1;
};

// Skill of a server driven seat.
enum class EBotLevel : uint8_t
{
	// One turn lookahead. The legal responses of the current turn are scored by
	// a hand heuristic: how many plays the rest of the hand still needs, which
	// cards the response spends, whether a bomb is worth opening, and whether
	// the seat that just played is a teammate. It never models what the other
	// seats hold, so it cannot tell a safe lead from one that runs into a bomb.
	BASIC = 0,
	// Determinized multi world playout. The unseen cards are sampled into the
	// other hands subject to the public action history, and every candidate
	// action is played forward in every sample. This is perfect information
	// Monte Carlo over determinized worlds, the approach Powley, Whitehouse and
	// Cowling used for Dou Dizhu when no trained value network is available. It
	// is not DouZero: there is no learning, so its strength comes only from the
	// search and has to be measured rather than assumed.
	ADVANCED = 1,
	// Expert level. Uses the same public-information contract and legal root
	// candidates as ADVANCED, but schedules rollouts fairly across worlds and
	// candidates, uses the full search budget, and evaluates truncated positions
	// with both teams' remaining plays and control cards instead of only a
	// landlord/plays difference. It is still a search, not a trained model.
	EXPERT = 2,
};

const char *BotLevelName(EBotLevel Level);
// Decides whether an empty seat in LOBBY should be filled by a bot.
// Choice: 1 = explicitly toggled to AI, 0 = explicitly toggled to human,
// -1 = unset (follows AutoFillBots / sv_ddz_bots).
inline bool SeatWantsLobbyBot(int Choice, bool AutoFillBots)
{
	return Choice == 1 || (Choice < 0 && AutoFillBots);
}
// Returns Default for values outside 0, 1 and 2, so a mistyped config cannot
// silently select a different level than the operator asked for.
EBotLevel BotLevelFromInt(int Value, EBotLevel Default = EBotLevel::ADVANCED);

// Everything a bot may know. No field comes from another seat's hand: the
// contents are this seat's own cards plus facts every seat could observe, which
// are the public action history, the number of cards still in each hand, the
// doubling and reveal flags, and the bottom cards once the landlord is known.
//
// A plain struct rather than a session reference keeps the search pure and lets
// the tests build a position directly instead of driving a session for dozens
// of ticks.
struct CBotObservation
{
	int m_Seat = -1;
	int m_SeatCount = 3;
	ESessionState m_State = ESessionState::LOBBY;
	CCardList m_Hand;
	// Cards still in each hand, as the table shows them.
	int m_aHandCounts[MAX_SEATS] = {};
	int m_aPlayCounts[MAX_SEATS] = {};
	bool m_aDoubled[MAX_SEATS] = {};
	bool m_aRevealed[MAX_SEATS] = {};
	// Every public action of this hand in order. The only record of what the
	// other seats played and passed on, and therefore the only thing that can
	// rule a sampled world out.
	std::vector<CActionRecord> m_aHistory;
	CPlay m_LastPlay;
	int m_LastPlaySeat = -1;
	bool m_RoundOpen = true;
	int m_HighestBid = 0;
	int m_LandlordSeat = -1;
	int m_LandlordCandidate = -1;
	int m_BombCount = 0;
	int m_BaseScore = 1;
	int m_MaxMultiplier = 1 << 20;
	bool m_RobEnabled = true;
	bool m_RevealEnabled = true;
	bool m_FarmerDoubleEnabled = true;
	bool m_CanReveal = false;
	bool m_CanDouble = false;
	// The bottom cards belong to the landlord. They are public once the
	// landlord is determined, and empty otherwise even when the server holds
	// them, because a bot must not see them earlier.
	bool m_BottomPublic = false;
	CCardList m_BottomCards;
	// Hands that are public by rule: a revealed landlord hand is visible to
	// every seat and spectator. Unrevealed opponent hands stay empty here, so
	// this field contains only facts already shown on the table.
	CCardList m_aPublicHands[MAX_SEATS];
};

// Cost of the search. The defaults are chosen for a single threaded server tick
// budget and are all overridden by config variables, so the operator can trade
// strength for latency without a rebuild.
struct CBotSearchSettings
{
	// Number of sampled distributions of the unseen cards.
	int m_Worlds = 8;
	// Playouts per world. Each repetition uses a different policy variant, so a
	// second playout follows a different line instead of repeating the first.
	int m_PlayoutsPerWorld = 2;
	// Plies a playout simulates before the position is scored heuristically.
	// A whole hand fits in about 40 plies, so 24 reaches the end of most hands.
	int m_MaxDepth = 24;
	// Root candidates kept for the search. The heuristic ranks every legal
	// response and only the best few are simulated.
	int m_MaxCandidates = 10;
	// Upper bound on simulated actions across the whole decision. A decision
	// that would exceed it stops early and reports what it managed to collect.
	int m_NodeBudget = 12000;
	// Reject a sampled world when a seat passed on a play it could have beaten
	// with a non bomb response. This is an assumption, not a rule: a strong
	// player may pass on purpose, so the search retries without it when too few
	// worlds survive.
	bool m_PassImpliesNoBeat = true;
	// Interleave candidate playouts over the same world/playout before moving to
	// the next stream. The expert level enables this so an early heuristic
	// candidate cannot consume the budget while later candidates stay unscored.
	bool m_FairScheduling = false;
};

// Why a decision did not complete its search path. A valid PLAYING position
// with consistent public counts must report NONE; the distinct failure classes
// keep a fixable public-observation/count issue apart from a genuine heuristic
// fallback.
enum class EBotFallbackReason : uint8_t
{
	NONE = 0,
	INVALID_OBSERVATION,
	INVALID_SETTINGS,
	NO_CANDIDATES,
	UNSEEN_POOL_FAILED,
	NO_WORLDS,
	NO_ACTION,
};
const char *BotFallbackReasonName(EBotFallbackReason Reason);

// What the search did, for the server log and for tests. A decision that fell
// back to BASIC reports it instead of pretending the search ran.
struct CBotDecision
{
	CAction m_Action;
	EBotLevel m_Level = EBotLevel::BASIC;
	int m_Worlds = 0;
	int m_RejectedWorlds = 0;
	int m_Candidates = 1;
	int m_Simulations = 0;
	int m_MaxDepthReached = 0;
	int m_Nodes = 0;
	double m_Value = 0.0;
	// Fraction of weighted search budget completed for the chosen candidate.
	// A negative value means no search coverage was available.
	double m_Coverage = -1.0;
	bool m_UsedSearch = false;
	bool m_FellBack = false;
	EBotFallbackReason m_FallbackReason = EBotFallbackReason::NONE;
};

// Picks one action for the seat described by the observation.
//
// Deterministic in (Observation, Level, Settings, Seed): the search uses its own
// splitmix64 stream and never reads a clock, a global RNG or another seat's
// hand, so the same call twice returns the same action.
//
// In the REVEAL phase an action other than REVEAL means declining the reveal,
// because declining is a separate call without a seat parameter. In every other
// phase the returned action can be applied with the matching session method.
//
// The advanced level samples the unseen cards into the other hands and plays
// each root candidate forward in every sample. That is determinized multi world
// lookahead with heuristic playouts, not a UCT tree and not a trained policy: its
// strength comes from the search alone and is measured, never assumed. The expert
// level uses the same public observation contract with a fair rollout schedule
// and a stronger two-team evaluation of truncated positions.
CBotDecision ChooseBotAction(const CBotObservation &Observation, EBotLevel Level,
	const CBotSearchSettings &Settings = CBotSearchSettings(), uint64_t Seed = 0);

// Number of plays the rest of the hand still needs under a greedy split. The
// order is rockets, bombs, airplane cores, pair straights, straights, and then
// trios, pairs and singles, where each trio may absorb one wing. A lower number
// is a better hand. Exposed so the heuristic is pinned by tests and so tuning
// does not need a running server. It is an estimate, not the exact minimum
// number of plays, and no rule depends on it.
int EstimateRemainingPlays(const CCardList &Hand);

// Bidding strength of a 17 card hand. Roughly "cards minus plays" plus a bonus
// for control cards (twos, jokers, bombs). Only the ordering matters; the bid
// thresholds in the implementation are calibrated against this scale.
int HandStrength(const CCardList &Hand);

// True when a farmer should double its own stake. Doubling is a separate action
// from the turn action, so it is queried once before the seat plays.
bool BotWantsToDouble(const CBotObservation &Observation, EBotLevel Level);

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_BOT_H
