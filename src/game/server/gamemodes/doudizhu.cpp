#include "doudizhu.h"

#include <game/gamecore.h>
#include <game/server/doudizhu/rules.h>
#include <game/server/entities/character.h>
#include <game/server/gamecontext.h>
#include <game/server/player.h>

#include <base/io.h>
#include <base/log.h>
#include <base/str.h>
#include <base/vmath.h>

#include <engine/shared/config.h>
#include <engine/shared/protocol.h>
#include <engine/storage.h>

#include <algorithm>
#include <cmath>

using namespace doudizhu;

namespace
{
// Avatar client ids for the two opponents are not fixed: every projected object
// takes an unused client id, see UpdateVisualIds. Ids 0..127 are all reachable
// for a current client, but an old client only accepts 16 or 64 of them, so the
// mapping is built per viewer instead of from a compile time constant.

// Largest aiming distance the client can reach with the default
// cl_mouse_max_distance. Everything clickable has to stay inside it.
constexpr float MAX_AIM_DISTANCE = 360.0f;

// The DDNetCharacter target coordinates are integers. The client only uses
// their direction, so a large factor keeps the direction accurate after the
// truncation to int.
constexpr float AIM_QUANTIZATION = 100.0f;

// Button slots. The slots are fixed so the hit targets do not move between
// phases; only the labels and the enabled mask change.
enum EButtonSlot
{
	BUTTON_SLOT_0 = 0,
	BUTTON_SLOT_1,
	BUTTON_SLOT_2,
	BUTTON_SLOT_3,
	NUM_BUTTON_SLOTS,
};

// The whole hand is projected and hit tested. The rule engine deals up to 20
// cards, and the layout spreads them over rows so every one stays inside the
// client aiming radius.
constexpr int VISIBLE_HAND_CARDS = doudizhu::MAX_HAND_CARDS;

void ClearMovementInput(CNetObj_PlayerInput *pInput)
{
	// Keep m_TargetX and m_TargetY: they are the cursor, not movement.
	pInput->m_Direction = 0;
	pInput->m_Jump = 0;
	pInput->m_Fire = 0;
	pInput->m_Hook = 0;
	pInput->m_WantedWeapon = 0;
	pInput->m_NextWeapon = 0;
	pInput->m_PrevWeapon = 0;
	pInput->m_PlayerFlags = 0;
}

bool HasUiFocus(int PlayerFlags)
{
	return (PlayerFlags & (PLAYERFLAG_IN_MENU | PLAYERFLAG_CHATTING | PLAYERFLAG_SCOREBOARD)) != 0;
}

const char *RelativeSeatLabel(int Relative)
{
	switch(Relative)
	{
	case 0: return "A";
	case 1: return "B";
	case 2: return "C";
	default: return "?";
	}
}
} // namespace

CGameControllerDouDizhu::CGameControllerDouDizhu(CGameContext *pGameServer) :
	IGameController(pGameServer)
{
	m_pGameType = "doudizhu";

	doudizhu::CConfig TableConfig;
	TableConfig.m_SeatCount = 3;
	TableConfig.m_BaseScore = 1;
	m_Session.Init(TableConfig);

	m_ProjectionInput.m_pLookTargetSeat = m_aLookTargetSeat;
	m_ProjectionInput.m_pSelected = nullptr;
	m_ProjectionInput.m_VisibleHandCards = VISIBLE_HAND_CARDS;
	m_ProjectionInput.m_pSeatIdentity = m_aSeatIdentity;

	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_aLookTargetSeat[Seat] = -1;
		m_aSeatIsBot[Seat] = false;
	}
	m_ProjectionInput.m_pSeatIsBot = m_aSeatIsBot;
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		m_aLastInput[Client] = {};
		m_aTestProjectionLastTick[Client + 1] = -1;
		m_aFlow[Client] = EClientFlow::LOBBY;
		m_aRegion[Client] = doudizhu::ERegion::LOBBY;
		m_aSpectateReturn[Client] = doudizhu::ERegion::LOBBY;
		for(int Head = 0; Head < doudizhu::CVisualId::CHAT_HEADS; Head++)
		{
			m_aChatHeadId[Client][Head] = -1;
			m_aChatHeadTick[Client][Head] = -1;
			m_aChatHeadSequence[Client][Head] = -1;
		}
		for(int Index = 0; Index < MAX_QUEUED_CHATS; Index++)
		{
			m_aQueuedChat[Index].m_aPending[Client] = false;
			m_aQueuedChat[Index].m_aSent[Client] = true;
		}
	}
	m_aTestProjectionLastTick[0] = -1;

	log_info("doudizhu", "controller initialized; seat_count=%d", m_Session.SeatCount());
}

CGameControllerDouDizhu::~CGameControllerDouDizhu() = default;

void CGameControllerDouDizhu::OnReset()
{
	IGameController::OnReset();
	m_Session.ResetToLobby();
	// The loading state belongs to the connection, not to the map lifetime: a
	// client that already prepared its skins must not have to click through the
	// whole list again after a map reset. Only the flow and the region are reset.
	m_ProjectionClientId = -1;
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_aLookTargetSeat[Seat] = -1;
		// ResetToLobby keeps bot seats ready, because a bot has nobody to press
		// Ready for it. Hand the seat back to the session as a human seat here,
		// so a stale bot does not stay seated and ready across a map reload;
		// FillBots seats bots again when the table actually needs them.
		m_aSeatIsBot[Seat] = false;
		m_Session.SetBot(Seat, false);
		ClearSelection(Seat);
		m_aSeatHandoff[Seat] = false;
		m_aSeatIdentity[Seat] = doudizhu::CVisualIdentity{};
	}
	m_BotThink.Reset();
	m_BotRetryTick = -1;
	m_TestInputCooldown = 0;
	m_TestInputStep = 0;
	m_TestInputCardCount = 0;
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		m_aTestLobbyCooldown[Client] = 0;
		m_aTestLobbyStep[Client] = 0;
	}
	m_TestProjectionHistoryCount = 0;
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
		m_aBotChoice[Seat] = -1;
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		m_aLastInput[Client] = {};
		m_aFireHeld[Client] = false;
		EndDrag(Client);
		// A client that had not finished loading stays in the resource room; a
		// prepared one goes back to the lobby. Nobody keeps a seat.
		m_aFlow[Client] = m_ResourceRoom.IsReady(Client) ? EClientFlow::LOBBY : EClientFlow::RESOURCE;
		m_aRegion[Client] = m_aFlow[Client] == EClientFlow::RESOURCE ? doudizhu::ERegion::RESOURCE : doudizhu::ERegion::LOBBY;
		m_aSpectateReturn[Client] = doudizhu::ERegion::LOBBY;
		for(int Head = 0; Head < doudizhu::CVisualId::CHAT_HEADS; Head++)
		{
			m_aChatHeadId[Client][Head] = -1;
			m_aChatHeadTick[Client][Head] = -1;
			m_aChatHeadSequence[Client][Head] = -1;
		}
		PlaceCharacter(Client);
	}
	// A message whose stand-in identity was already replaced by the reset cannot
	// be delivered with the correct name any more.
	for(int Index = 0; Index < MAX_QUEUED_CHATS; Index++)
		m_aQueuedChat[Index] = CQueuedChat{};
	m_QueuedChatNext = 0;
	m_QueuedChatSequence = 0;
	m_LastDragState = ESessionState::LOBBY;
	m_LastDragActingSeat = -1;
}

void CGameControllerDouDizhu::ClearSelection(int Seat)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	std::fill(std::begin(m_aSelected[Seat]), std::end(m_aSelected[Seat]), false);
	m_aSelectedCount[Seat] = 0;
}

void CGameControllerDouDizhu::EndDrag(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	m_aDragging[ClientId] = false;
	std::fill(std::begin(m_aDragVisited[ClientId]), std::end(m_aDragVisited[ClientId]), false);
}

// Fills m_aVisualId for one viewer. A projected object may reuse the id of a
// real client as long as that client's own player object is suppressed for this
// viewer, which is what SnapPlayer does for every foreign client. Only the
// viewer itself always keeps its real id, because the stock path snaps it.
void CGameControllerDouDizhu::UpdateVisualIds(int ViewerClientId)
{
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
		m_aClientOccupied[Client] = false;
	if(ViewerClientId >= 0 && ViewerClientId < MAX_CLIENTS && GameServer()->m_apPlayers[ViewerClientId] != nullptr)
		m_aClientOccupied[ViewerClientId] = true;
	// A demo has no local tee and no suppressed players, so every real id has to
	// stay free for the stock path.
	if(ViewerClientId < 0)
	{
		for(int Client = 0; Client < MAX_CLIENTS; Client++)
			m_aClientOccupied[Client] = GameServer()->m_apPlayers[Client] != nullptr;
	}
	BuildVisualIdMap(m_aClientOccupied, ViewerClientId, m_aVisualId);
	for(int Slot = 0; Slot < CVisualId::COUNT; Slot++)
		m_ProjectionInput.m_aVisualId[Slot] = m_aVisualId[Slot];
	if(ViewerClientId >= 0 && ViewerClientId < MAX_CLIENTS)
	{
		for(int Head = 0; Head < CVisualId::CHAT_HEADS; Head++)
		{
			const int Id = m_aVisualId[CVisualId::ChatHead(Head)];
			if(m_aChatHeadId[ViewerClientId][Head] == Id)
				continue;
			// The slot now names another client id, so the identity the receiver
			// was shown belongs to the old id and the waiting window restarts.
			m_aChatHeadId[ViewerClientId][Head] = Id;
			m_aChatHeadTick[ViewerClientId][Head] = -1;
			m_aChatHeadSequence[ViewerClientId][Head] = -1;
		}
	}
}

// Converts the session deadline into a freeze window the client can draw as a
// countdown bar. The window has to be fixed for the whole phase: a start that
// moves with the clock would shorten the maximum at the same rate as the
// remaining time, and the bar would stay near full forever.
void CGameControllerDouDizhu::UpdateFreezeWindows(int ServerTick)
{
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_aFreezeStart[Seat] = 0;
		m_aFreezeEnd[Seat] = 0;
	}

	if(m_Session.ActingSeat() < 0 || m_Session.DeadlineTicks() <= 0 || m_Session.StateDurationTicks() <= 0)
		return;

	const int End = ServerTick + m_Session.DeadlineTicks();
	int Start = End - m_Session.StateDurationTicks();
	int Shift = 0;
	// The client only draws a bar when the start is not zero, so a phase that
	// began at server tick zero is shifted as a whole. Shifting both ends keeps
	// the length, and therefore the progress, unchanged.
	if(Start <= 0)
	{
		Shift = 1 - Start;
		Start += Shift;
	}
	const int Acting = m_Session.ActingSeat();
	if(Acting < 0 || Acting >= MAX_SEATS)
		return;
	m_aFreezeStart[Acting] = Start;
	m_aFreezeEnd[Acting] = End + Shift;
}

// Local acceptance scaffolding. A headless desktop cannot deliver synthetic
// input, so the server plays seats 1 and 2 itself. Gated by `sv_ddz_test_auto`,
// which defaults to 0 and is only read here.
//
// Seat 0 is owned by the input driver whenever `sv_ddz_test_input` is set. The
// two drivers are complementary rather than exclusive: the session only
// delegates a seat on a deadline expiry for BIDDING and later, and never in
// LOBBY (src/game/server/doudizhu/session.cpp:956-988), so a seat that does not
// press Ready itself keeps the table in LOBBY forever.
void CGameControllerDouDizhu::AutoPlayForTest()
{
	if(m_TestAutoCooldown > 0)
	{
		m_TestAutoCooldown--;
		return;
	}

	const int SeatCount = m_Session.SeatCount();
	const bool SeatZeroIsDriven = Config()->m_SvDdzTestInput != 0;
	char aError[128] = "";
	bool Applied = false;
	const char *pAction = nullptr;

	switch(m_Session.State())
	{
	case ESessionState::LOBBY:
	{
		// Only start when every seat is occupied, otherwise Ready() is rejected.
		bool AllSeated = true;
		for(int Seat = 0; Seat < SeatCount; Seat++)
		{
			if(!m_Session.Seat(Seat).m_Connected || m_Session.Seat(Seat).m_ClientId < 0)
				AllSeated = false;
		}
		if(!AllSeated)
			return;
		for(int Seat = 0; Seat < SeatCount; Seat++)
		{
			if(Seat == 0 && SeatZeroIsDriven)
				continue;
			if(m_Session.Seat(Seat).m_Ready)
				continue;
			if(m_Session.Ready(Seat, aError, sizeof(aError)))
			{
				Applied = true;
				pAction = "ready";
			}
		}
		break;
	}
	case ESessionState::BIDDING:
	{
		const int Seat = m_Session.ActingSeat();
		if(Seat == 0 && SeatZeroIsDriven)
			break;
		if(Seat >= 0 && m_Session.Bid(Seat, std::min(3, m_Session.HighestBid() + 1), aError, sizeof(aError)))
		{
			Applied = true;
			pAction = "bid";
		}
		break;
	}
	case ESessionState::ROBBING:
	{
		const int Seat = m_Session.ActingSeat();
		if(Seat == 0 && SeatZeroIsDriven)
			break;
		if(Seat >= 0 && m_Session.DeclineRob(Seat, aError, sizeof(aError)))
		{
			Applied = true;
			pAction = "decline-rob";
		}
		break;
	}
	case ESessionState::REVEAL:
		// DeclineReveal has no seat parameter: it belongs to the landlord.
		if(SeatZeroIsDriven && m_Session.LandlordSeat() == 0)
			break;
		if(m_Session.DeclineReveal(aError, sizeof(aError)))
		{
			Applied = true;
			pAction = "decline-reveal";
		}
		break;
	case ESessionState::PLAYING:
	{
		const int Seat = m_Session.ActingSeat();
		if(Seat < 0)
			break;
		if(Seat == 0 && SeatZeroIsDriven)
			break;
		const CCardList &Hand = m_Session.Seat(Seat).m_Hand;
		const std::vector<CPlay> Responses = LegalResponses(Hand, m_Session.LastPlay());
		if(!Responses.empty() && m_Session.Play(Seat, Responses.front().m_Cards, aError, sizeof(aError)))
		{
			Applied = true;
			pAction = "play";
		}
		else if(m_Session.IsRoundOpen() && m_Session.Pass(Seat, aError, sizeof(aError)))
		{
			Applied = true;
			pAction = "pass";
		}
		break;
	}
	default:
		break;
	}

	if(Applied)
	{
		m_TestAutoCooldown = Config()->m_SvDdzTestAutoTicks;
		log_info("doudizhu-test", "auto action=%s state=%s seat=%d", pAction, SessionStateName(m_Session.State()), m_Session.ActingSeat());
	}
	else if(aError[0] != '\0')
	{
		// A rejected action must not spin every tick.
		m_TestAutoCooldown = Config()->m_SvDdzTestAutoTicks;
		log_info("doudizhu-test", "auto action rejected: %s", aError);
	}
}

// Global level, with the per seat override taking precedence when it is set.
//
// A level is resolved once, when the seat becomes a bot, and then kept in
// `m_aBotLevel`. Switching the search under a running hand would make two turn
// decisions of the same seat use different cost budgets, which is neither a
// product behaviour nor reproducible in a log.
doudizhu::EBotLevel CGameControllerDouDizhu::ResolveBotLevel(int Seat)
{
	int Override = -1;
	switch(Seat)
	{
	case 0: Override = Config()->m_SvDdzBotLevelSeat0; break;
	case 1: Override = Config()->m_SvDdzBotLevelSeat1; break;
	case 2: Override = Config()->m_SvDdzBotLevelSeat2; break;
	default: break;
	}
	if(Override >= 0)
		return doudizhu::BotLevelFromInt(Override, doudizhu::EBotLevel::BASIC);
	return doudizhu::BotLevelFromInt(Config()->m_SvDdzBotLevel, doudizhu::EBotLevel::ADVANCED);
}

doudizhu::EBotLevel CGameControllerDouDizhu::BotLevelForSeat(int Seat) const
{
	if(Seat < 0 || Seat >= doudizhu::MAX_SEATS)
		return doudizhu::EBotLevel::BASIC;
	return m_aBotLevel[Seat];
}

// The read only view of the table a bot may reason from. Every field is either
// the bot's own hand or a fact on the table: the action record, the card counts,
// the doubling and reveal flags, and the bottom cards once the landlord is
// known. Another seat's hand is only ever read as its size.
doudizhu::CBotObservation CGameControllerDouDizhu::BuildBotObservation(int Seat) const
{
	doudizhu::CBotObservation Observation;
	if(Seat < 0 || Seat >= m_Session.SeatCount())
		return Observation;

	Observation.m_Seat = Seat;
	Observation.m_SeatCount = m_Session.SeatCount();
	Observation.m_State = m_Session.State();
	Observation.m_Hand = m_Session.Seat(Seat).m_Hand;
	for(int Other = 0; Other < Observation.m_SeatCount; Other++)
	{
		Observation.m_aHandCounts[Other] = static_cast<int>(m_Session.Seat(Other).m_Hand.size());
		Observation.m_aPlayCounts[Other] = m_Session.Seat(Other).m_PlayCount;
		Observation.m_aDoubled[Other] = m_Session.Seat(Other).m_Doubled;
		Observation.m_aRevealed[Other] = m_Session.Seat(Other).m_Revealed;
	}
	Observation.m_aHistory = m_Session.ActionHistory();
	Observation.m_LastPlay = m_Session.LastPlay();
	Observation.m_LastPlaySeat = m_Session.LastPlaySeat();
	Observation.m_RoundOpen = m_Session.IsRoundOpen();
	Observation.m_HighestBid = m_Session.HighestBid();
	Observation.m_LandlordSeat = m_Session.LandlordSeat();
	Observation.m_LandlordCandidate = m_Session.LandlordCandidate();
	Observation.m_BombCount = m_Session.BombCount();
	Observation.m_BaseScore = m_Session.Config().m_BaseScore;
	Observation.m_MaxMultiplier = m_Session.Config().m_MaxMultiplier;
	Observation.m_RobEnabled = m_Session.Config().m_RobEnabled;
	Observation.m_RevealEnabled = m_Session.Config().m_RevealEnabled;
	Observation.m_FarmerDoubleEnabled = m_Session.Config().m_FarmerDoubleEnabled;
	Observation.m_CanReveal = m_Session.CanLandlordReveal() && m_Session.LandlordSeat() == Seat;
	Observation.m_CanDouble = m_Session.CanDouble(Seat);
	// The bottom cards belong to the landlord. Before the landlord exists they
	// are a secret even to the server driven seats, so the field stays empty.
	Observation.m_BottomPublic = m_Session.BottomCardsPublic();
	if(Observation.m_BottomPublic)
		Observation.m_BottomCards = m_Session.BottomCards();
	return Observation;
}

// Fills seats that no client occupies with server driven seats, so a single
// human can play a hand without waiting for two more clients, and so the lobby
// thumbnail shows a full table.
//
// Only runs in LOBBY: a bot must never appear in the middle of a hand, because
// taking over a seat mid hand would change who holds which cards. A joining
// client always takes such a seat over (see CanJoinTable), and the acceptance
// driver wins over bots so both mechanisms never drive the same seat.
void CGameControllerDouDizhu::FillBots()
{
	if(!Config()->m_SvDdzBots)
		return;
	if(Config()->m_SvDdzTestAuto)
		return;
	if(m_Session.State() != ESessionState::LOBBY)
		return;

	for(int Seat = 0; Seat < m_Session.SeatCount(); Seat++)
	{
		const bool IsBot = m_Session.IsBot(Seat);
		m_aSeatIsBot[Seat] = IsBot;
		if(m_Session.Seat(Seat).m_ClientId >= 0 || IsBot)
			continue;
		// A seat the player explicitly turned human in this lobby stays empty, so
		// the switch above it has a visible effect instead of being undone by the
		// very next fill.
		if(m_aBotChoice[Seat] == 0)
			continue;
		m_Session.SetBot(Seat, true);
		m_aSeatIsBot[Seat] = true;
		m_aBotLevel[Seat] = ResolveBotLevel(Seat);
		m_aLookTargetSeat[Seat] = -1;
		ClearSelection(Seat);
		RefreshSeatIdentity(Seat);
		log_info("doudizhu", "bot seated; seat=%d level=%s", Seat, doudizhu::BotLevelName(m_aBotLevel[Seat]));
	}
}

// Starts the hand when the lobby is already complete without a further Ready
// press. Ready() performs this check only inside the call that sets m_Ready, so
// a seat that turns ready afterwards (SetBot through the lobby AI switch) leaves
// every seat occupied and ready with nobody to notice.
//
// A table without a single human is never started: it would play hand after hand
// on its own, and nobody asked for that. The thumbnail table still shows the
// seats, which is the point of filling them.
void CGameControllerDouDizhu::StartHandWhenLobbyReady()
{
	if(!m_Session.HasHumanSeat())
		return;
	char aError[128] = "";
	if(!m_Session.TryStartFullTable(aError, sizeof(aError)))
		return;
	log_info("doudizhu", "lobby auto start; seat_count=%d", m_Session.SeatCount());
}

// Plays one action for the seat the server owns, through the same public
// wrappers a client action uses. The cooldown keeps a whole hand from being
// played out in a fraction of a second, so a human can follow what happens.
//
// The decision comes from `ChooseBotAction`, which receives a read only view of
// the table: the bot's own hand plus public facts. The search inside it works on
// local copies, so nothing here can change the live session except through the
// validated wrapper that applies the chosen action.
bool CGameControllerDouDizhu::DriveBotSeat(char *pError, int ErrorSize)
{
	if(Config()->m_SvDdzTestAuto)
		return false;

	const int Seat = m_Session.ActingSeat();
	if(Seat < 0 || !m_Session.IsBot(Seat))
	{
		m_BotThink.Reset();
		return false;
	}

	// One think window per bot turn: phase, acting seat and the phase start tick
	// identify the turn, so the next trick of the same seat waits again instead
	// of acting immediately.
	if(!m_BotThink.Ready(Seat, m_Session.State(), m_Session.StateStartTick(), m_Session.TickCount()))
		return false;

	// A rejected action must not be retried every tick: the rule has not changed,
	// so waiting for the next turn is the only useful response.
	if(m_BotRetryTick >= 0 && m_Session.TickCount() < m_BotRetryTick)
		return false;

	const int ThinkTicks = doudizhu::CBotThinkGate::THINK_TICKS;
	const doudizhu::EBotLevel Level = BotLevelForSeat(Seat);
	const ESessionState State = m_Session.State();

	doudizhu::CBotSearchSettings Settings;
	Settings.m_Worlds = Config()->m_SvDdzBotWorlds;
	Settings.m_PlayoutsPerWorld = Config()->m_SvDdzBotPlayouts;
	Settings.m_MaxDepth = Config()->m_SvDdzBotDepth;
	Settings.m_NodeBudget = Config()->m_SvDdzBotNodes;

	const doudizhu::CBotObservation Observation = BuildBotObservation(Seat);
	// The seed mixes only integer facts of this position, so the same turn of the
	// same hand is reproducible without reading a clock.
	uint64_t Seed = static_cast<uint64_t>(m_Session.HandIndex() + 1) * 0x9E3779B97F4A7C15ULL;
	Seed ^= static_cast<uint64_t>(m_Session.TickCount() + 1) * 0xBF58476D1CE4E5B9ULL;
	Seed ^= (static_cast<uint64_t>(Seat) + 1) * 0x94D049BB133111EBULL;
	Seed ^= static_cast<uint64_t>(static_cast<int>(State)) * 0xD6E8FEB86659FD93ULL;

	const doudizhu::CBotDecision Decision = doudizhu::ChooseBotAction(Observation, Level, Settings, Seed);
	const CAction &Action = Decision.m_Action;

	bool Applied = false;
	switch(State)
	{
	case ESessionState::LOBBY:
		// The seat is already marked ready by SetBot, so there is nothing to do.
		break;
	case ESessionState::BIDDING:
		Applied = m_Session.Bid(Seat, Action.m_Value, pError, ErrorSize);
		break;
	case ESessionState::ROBBING:
		Applied = Action.m_Type == EActionType::ROB ? m_Session.Rob(Seat, pError, ErrorSize) :
												m_Session.DeclineRob(Seat, pError, ErrorSize);
		break;
	case ESessionState::REVEAL:
		Applied = Action.m_Type == EActionType::REVEAL ? m_Session.Reveal(Seat, pError, ErrorSize) :
												  m_Session.DeclineReveal(pError, ErrorSize);
		break;
	case ESessionState::PLAYING:
	{
		// Doubling is a separate one time action every farmer may take before its
		// first play. A rejected double is not a failed turn: the play follows.
		if(doudizhu::BotWantsToDouble(Observation, Level))
		{
			char aDoubleError[128] = "";
			if(m_Session.Double(Seat, aDoubleError, sizeof(aDoubleError)))
				log_info("doudizhu", "bot double; seat=%d level=%s", Seat, doudizhu::BotLevelName(Level));
		}
		if(Action.m_Type == EActionType::PLAY)
			Applied = m_Session.Play(Seat, Action.m_Cards, pError, ErrorSize);
		else
			Applied = m_Session.Pass(Seat, pError, ErrorSize);
		break;
	}
	default:
		break;
	}

	if(Applied)
	{
		log_info("doudizhu", "bot action; seat=%d state=%s think_ticks=%d level=%s type=%s worlds=%d candidates=%d sims=%d depth=%d nodes=%d rejected=%d fallback=%d",
			Seat, SessionStateName(State), ThinkTicks, doudizhu::BotLevelName(Level), ActionTypeName(Action.m_Type),
			Decision.m_Worlds, Decision.m_Candidates, Decision.m_Simulations, Decision.m_MaxDepthReached,
			Decision.m_Nodes, Decision.m_RejectedWorlds, Decision.m_FellBack ? 1 : 0);
		if(Decision.m_FellBack)
			log_warn("doudizhu", "bot search fallback; seat=%d level=%s state=%s worlds=%d rejected=%d",
				Seat, doudizhu::BotLevelName(Level), SessionStateName(State), Decision.m_Worlds, Decision.m_RejectedWorlds);
		// The applied action ends this think window; the next turn starts a new one.
		m_BotThink.Reset();
		m_BotRetryTick = -1;
	}
	else if(pError != nullptr && pError[0] != '\0')
	{
		m_BotRetryTick = m_Session.TickCount() + doudizhu::CBotThinkGate::THINK_TICKS;
		log_info("doudizhu", "bot action rejected; seat=%d level=%s error=%s", Seat, doudizhu::BotLevelName(Level), pError);
	}
	return Applied;
}

// Rotates seat B's look target so each captured frame exercises a different
// eye mapping. Purely a test aid, gated by `sv_ddz_test_look`.
//
// The sweep deliberately does not use seat 0. Seat 0 is driven through the raw
// input path, and that driver always aims at its own hand, which sets the look
// target back to -1 (see UpdateLookTarget). Under this design "aiming at a card"
// and "looking at an opponent" are the same input field, so seat 0 cannot hold a
// look target while playing. Seat 1 is idle, so it is the observable subject.
void CGameControllerDouDizhu::SweepLookTargetForTest()
{
	static const int s_aPattern[] = {-1, 0, 2};
	const int Steps = static_cast<int>(std::size(s_aPattern));
	const int Period = 4 * 50;
	if(Server()->Tick() % Period != 0)
		return;
	m_TestLookPhase = (m_TestLookPhase + 1) % Steps;
	m_aLookTargetSeat[1] = s_aPattern[m_TestLookPhase];
	log_info("doudizhu-test", "look target of seat 1 -> %d tick=%d", m_aLookTargetSeat[1], Server()->Tick());
}

// Drives one pre-play button press through the real raw input path. Every phase
// before PLAYING is a button press, so Ready, Bid, Rob and Reveal all go through
// the same hit test and label dispatch a client would use.
//
// A press is three frames: aim, fire and release. The frames are spread over
// ticks because `HandleDirectInput` overwrites `m_aLastInput` on every call
// (src/game/server/gamemodes/doudizhu.cpp, the cache assignment before the edge
// detection), so two calls in one tick would see their own previous frame and
// never produce an edge.
void CGameControllerDouDizhu::DriveButtonForTest(int ClientId)
{
	constexpr int STEP_COOLDOWN = 6;
	constexpr int SEAT = 0;

	if(m_Session.SeatOfClient(ClientId) != SEAT)
		return;

	if(m_TestInputCooldown > 0)
	{
		m_TestInputCooldown--;
		return;
	}

	// Refresh the button set for this viewer, then pick the label this phase
	// should press. Anything that is not offered is skipped rather than forced.
	UpdateProjectionInput(SEAT);
	static const char *const s_apPreferred[] = {"Ready", "Bid1", "Bid2", "Bid3", "NoBid", "NoRob", "NoShow"};
	const char *pWanted = nullptr;
	if(m_Session.State() == ESessionState::LOBBY)
	{
		if(m_Session.Seat(SEAT).m_Ready)
		{
			m_TestInputCooldown = STEP_COOLDOWN;
			return;
		}
		pWanted = "Ready";
	}
	else
	{
		for(const char *pCandidate : s_apPreferred)
		{
			for(int Slot = 0; Slot < NUM_BUTTON_SLOTS; Slot++)
			{
				if(!m_ProjectionInput.m_aButtons[Slot] || m_ProjectionInput.m_apButtonNames[Slot] == nullptr)
					continue;
				if(str_comp(m_ProjectionInput.m_apButtonNames[Slot], pCandidate) == 0)
				{
					pWanted = pCandidate;
					break;
				}
			}
			if(pWanted != nullptr)
				break;
		}
	}

	int ButtonSlot = -1;
	for(int Slot = 0; Slot < NUM_BUTTON_SLOTS; Slot++)
	{
		if(!m_ProjectionInput.m_aButtons[Slot] || m_ProjectionInput.m_apButtonNames[Slot] == nullptr)
			continue;
		if(pWanted != nullptr && str_comp(m_ProjectionInput.m_apButtonNames[Slot], pWanted) != 0)
			continue;
		if(pWanted == nullptr)
			continue;
		ButtonSlot = Slot;
		break;
	}

	if(ButtonSlot < 0)
	{
		// Nothing this seat can press right now; wait without spinning.
		m_TestInputStep = 0;
		m_TestInputCooldown = STEP_COOLDOWN;
		return;
	}

	float TargetX = 0.0f, TargetY = 0.0f;
	CLayout::ButtonOffset(ButtonSlot, &TargetX, &TargetY);

	CNetObj_PlayerInput Input = {};
	Input.m_TargetX = round_to_int(TargetX);
	Input.m_TargetY = round_to_int(TargetY);
	Input.m_Fire = m_TestInputStep == 1 ? 1 : 0;
	Input.m_Jump = 0;

	HandleDirectInput(ClientId, &Input);

	log_info("doudizhu-test", "input step=%d seat=%d client_id=%d phase=%s action=%s button=%d selected=%d",
		m_TestInputStep, SEAT, ClientId, SessionStateName(m_Session.State()),
		pWanted != nullptr ? pWanted : "none", ButtonSlot, m_aSelectedCount[SEAT]);

	m_TestInputStep++;
	if(m_TestInputStep >= 3)
	{
		m_TestInputStep = 0;
		// The action changed the state, so the next dump is worth having.
		m_aTestProjectionLastTick[ClientId + 1] = -1000;
	}
	m_TestInputCooldown = STEP_COOLDOWN;
}

// Drives seat 0 through the real raw input path. There is no synthetic input
// entry point in the server: `HandleDirectInput` is only called from
// `CGameContext::OnClientDirectInput` (src/game/server/gamecontext.cpp:1604),
// which needs a network packet. The acceptance desktop cannot send one, so this
// scaffold calls the same function with a synthesised `CNetObj_PlayerInput`.
// Everything downstream - hit testing, the input edge from `m_aLastInput`, the
// selection toggle, `ApplyInputAction` and the button dispatch - is the real
// code path a client would exercise.
void CGameControllerDouDizhu::DriveInputForTest()
{
	constexpr int STEP_COOLDOWN = 6;
	constexpr int SEAT = 0;

	if(m_TestInputCooldown > 0)
	{
		m_TestInputCooldown--;
		return;
	}

	const int ClientId = m_Session.ClientInSeat(SEAT);
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;

	// Everything before PLAYING is driven through the same buttons a client
	// sees, so Ready, the bid, the rob decline and the reveal decline all go
	// through the real hit test and label dispatch as well.
	if(m_Session.State() != ESessionState::PLAYING)
	{
		DriveButtonForTest(ClientId);
		return;
	}

	if(m_Session.ActingSeat() != SEAT)
	{
		// Not this seat's turn. The sequence is paused, not dropped: a bot seat
		// acts on a 20 tick cooldown while one response needs 18 ticks of clicks
		// plus a confirm frame, so dropping it here would mean seat 0 never
		// reaches its confirm while bots hold the turn. The selected cards stay
		// selected for the same reason: `TryPressButton` only clears them after a
		// successful play. Resuming re-validates them against whatever the bots
		// played meanwhile, see below.
		//
		// The cooldown is left alone rather than reset: it has already elapsed while
		// the bots held the turn, so resetting it here would add a needless delay to
		// the first frame after the turn comes back.
		return;
	}

	const CCardList &Hand = m_Session.Seat(SEAT).m_Hand;
	const int HandSize = static_cast<int>(Hand.size());

	// A resumed sequence has to be checked before it is walked any further. The
	// bots may have played while the turn was theirs, so the cards picked for the
	// old `m_LastPlay` can be illegal now. Rebuilding the sequence from scratch is
	// cheap compared to a rejected confirm, which is what this scaffolding is
	// meant to observe.
	//
	// A step past the confirm frame means the sequence already finished; that case
	// is a normal end, not a drop, so it only resets the counter.
	const int ResumeCardFrames = 3 * m_TestInputCardCount;
	if(m_TestInputStep > ResumeCardFrames)
	{
		m_TestInputStep = 0;
		m_TestInputCardCount = 0;
	}
	else if(m_TestInputStep > 0 && m_TestInputCardCount > 0)
	{
		bool Resume = true;
		CCardList Selected;
		for(int Slot = 0; Slot < m_TestInputCardCount; Slot++)
		{
			const int Index = m_aTestInputCards[Slot];
			if(Index < 0 || Index >= HandSize)
			{
				Resume = false;
				break;
			}
			Selected.push_back(Hand[Index]);
		}
		if(Resume)
		{
			const CPlay SelectedPlay = EvaluatePlay(Selected);
			if(!SelectedPlay.IsValid() || !CanFollow(SelectedPlay, m_Session.LastPlay()))
				Resume = false;
		}
		if(!Resume)
		{
			// The selection no longer matches the table. Clear it so the next pass
			// re-picks a legal response; the cards themselves stay selected in the
			// controller, so they are deselected one by one below.
			for(int Slot = 0; Slot < m_TestInputCardCount; Slot++)
			{
				const int Index = m_aTestInputCards[Slot];
				if(Index >= 0 && Index < MAX_HAND_CARDS && m_aSelected[SEAT][Index])
				{
					m_aSelected[SEAT][Index] = false;
					m_aSelectedCount[SEAT]--;
				}
			}
			m_TestInputStep = 0;
			m_TestInputCardCount = 0;
			log_info("doudizhu-test", "input resume dropped; seat=%d last_play_seat=%d", SEAT, m_Session.LastPlaySeat());
		}
	}

	// Resolve the response to click once, at the start of the sequence. Every
	// card of the response has to be clicked, because a partially selected
	// response is not a legal play and the confirm would be rejected
	// (src/game/server/gamemodes/doudizhu.cpp, the Play label branch). The click
	// also has to land on a card the hit test can reach, because
	// `HitTestHandCard` only walks `min(HandSize, m_VisibleHandCards)` entries
	// (src/game/server/doudizhu/presentation.cpp:328). The whole hand is visible
	// now, so this normally admits every response; the check stays because a
	// future layout may project fewer cards than the hand holds.
	if(m_TestInputStep == 0 && m_TestInputCardCount == 0)
	{
		const int Visible = std::min(HandSize, VISIBLE_HAND_CARDS);
		const std::vector<CPlay> Responses = LegalResponses(Hand, m_Session.LastPlay());
		for(const CPlay &Response : Responses)
		{
			if(Response.m_Cards.empty() || static_cast<int>(Response.m_Cards.size()) > MAX_TEST_INPUT_CARDS)
				continue;
			int aIndices[MAX_TEST_INPUT_CARDS] = {};
			int Count = 0;
			bool AllVisible = true;
			for(const CCard &Card : Response.m_Cards)
			{
				int Index = -1;
				for(int Candidate = 0; Candidate < Visible; Candidate++)
				{
					if(Hand[Candidate] != Card)
						continue;
					bool Taken = false;
					for(int Used = 0; Used < Count; Used++)
					{
						if(aIndices[Used] == Candidate)
						{
							Taken = true;
							break;
						}
					}
					if(!Taken)
					{
						Index = Candidate;
						break;
					}
				}
				if(Index < 0)
				{
					AllVisible = false;
					break;
				}
				aIndices[Count++] = Index;
			}
			if(AllVisible && Count > 0)
			{
				for(int Slot = 0; Slot < Count; Slot++)
					m_aTestInputCards[Slot] = aIndices[Slot];
				m_TestInputCardCount = Count;
				break;
			}
		}
	}

	if(m_TestInputCardCount == 0)
	{
		// No legal response in hand. When the round is open for a follow-up, a real
		// player clicks Pass; without this branch the scaffold would sit out the whole
		// 1500 tick play deadline on every such turn, and a hand would never finish
		// inside an acceptance run. Leading has no pass, so that case keeps waiting.
		if(!m_Session.IsRoundOpen())
		{
			// Go through the button path rather than calling Session::Pass directly,
			// so the click, the hit test and the label dispatch are the ones a client
			// would exercise.
			UpdateProjectionInput(SEAT);
			for(int Slot = 0; Slot < NUM_BUTTON_SLOTS; Slot++)
			{
				if(!m_ProjectionInput.m_aButtons[Slot] || m_ProjectionInput.m_apButtonNames[Slot] == nullptr)
					continue;
				if(str_comp(m_ProjectionInput.m_apButtonNames[Slot], "Pass") != 0)
					continue;
				float OffsetX = 0.0f, OffsetY = 0.0f;
				CLayout::ButtonOffset(Slot, &OffsetX, &OffsetY);
				log_info("doudizhu-test", "input pass; seat=%d last_play_seat=%d slot=%d", SEAT, m_Session.LastPlaySeat(), Slot);
				TryPressButton(SEAT, vec2(OffsetX, OffsetY));
				break;
			}
			m_TestInputCooldown = STEP_COOLDOWN;
			return;
		}
		m_TestInputCooldown = STEP_COOLDOWN;
		return;
	}

	// Each card costs three frames (aim, fire, release); two more frames commit
	// and release the confirm key.
	const int CardFrames = 3 * m_TestInputCardCount;
	int Index = -1;
	bool Fire = false;
	bool Jump = false;
	if(m_TestInputStep < CardFrames)
	{
		Index = m_aTestInputCards[m_TestInputStep / 3];
		Fire = m_TestInputStep % 3 == 1;
	}
	else if(m_TestInputStep == CardFrames)
	{
		Jump = true;
	}

	CNetObj_PlayerInput Input = {};
	if(Index >= 0)
	{
		// The target is the resting offset of the card being clicked. The frame
		// that fires always happens before that card is selected, so the resting
		// offset is where the hit test looks. `ViewerRelativeTarget` is the
		// identity here: `CCameraInfo::Reset` leaves zoom at 1 and deadzone and
		// follow factor at 0 (src/game/server/player.cpp:1164-1170), so
		// `ConvertTargetToWorld` (src/game/server/player.cpp:1116-1128) reduces
		// to `Position + Target` and the position is `ClientOrigin()`.
		float TargetX = 0.0f, TargetY = 0.0f;
		CLayout::HandCardOffset(Index, false, &TargetX, &TargetY);
		Input.m_TargetX = round_to_int(TargetX);
		Input.m_TargetY = round_to_int(TargetY);
	}
	else
	{
		// Keep the cursor where the last card was, so the confirm frame cannot
		// accidentally hit a button instead.
		Input.m_TargetX = 0;
		Input.m_TargetY = round_to_int(CLayout::HAND_Y);
	}
	Input.m_Fire = Fire ? 1 : 0;
	Input.m_Jump = Jump ? 1 : 0;

	HandleDirectInput(ClientId, &Input);

	log_info("doudizhu-test", "input step=%d seat=%d client_id=%d index=%d cards=%d selected=%d last_play_seat=%d",
		m_TestInputStep, SEAT, ClientId, Index, m_TestInputCardCount, m_aSelectedCount[SEAT], m_Session.LastPlaySeat());

	if(m_TestInputStep == CardFrames)
	{
		char aCards[64] = "";
		FormatCards(m_Session.LastPlay().m_Cards, aCards, sizeof(aCards));
		log_info("doudizhu-test", "input confirm seat=%d last_play_seat=%d cards=%s selected=%d tick=%d",
			SEAT, m_Session.LastPlaySeat(), aCards, m_aSelectedCount[SEAT], Server()->Tick());
	}

	m_TestInputStep++;
	if(m_TestInputStep > CardFrames + 1)
	{
		m_TestInputStep = 0;
		m_TestInputCardCount = 0;
	}
	// Force the next snapshot to be recorded: item 6 has to distinguish the
	// lifted state from the post-confirm state, and a throttled single file
	// would only keep the last of them.
	m_aTestProjectionLastTick[ClientId + 1] = -1000;
	m_TestInputCooldown = STEP_COOLDOWN;
}

void CGameControllerDouDizhu::Tick()
{
	IGameController::Tick();
	const doudizhu::ESessionState PreviousState = m_Session.State();
	m_Session.Tick();

	// Resource room. A client that presses LOAD watches the list fill; the moment
	// the last entry has settled it is done and may enter the lobby, so it is
	// moved there instead of having to click again. The state is kept per
	// connection across respawn and settlement, and only a disconnect clears it.
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		if(GameServer()->m_apPlayers[Client] == nullptr)
			continue;
		if(Config()->m_SvDdzResourceRoom)
		{
			if(m_ResourceRoom.Tick(Client, Server()->Tick()))
			{
				GameServer()->SendChatTarget(Client, "doudizhu: resources ready. Click JOIN to take a seat, or SPECTATE to watch.");
				log_info("doudizhu", "resource load done; client_id=%d", Client);
				MoveClientToLobby(Client);
			}
		}
		else if(!m_ResourceRoom.IsReady(Client))
		{
			// With the room disabled there is nothing to load, so the connection is
			// treated as prepared from the first tick on.
			m_ResourceRoom.ForceReady(Client);
		}
	}

	// Leaving the settlement returns every seated human to the lobby. The seats
	// themselves are released here rather than in the session, because the session
	// keeps the score: only the client binding and the cards of the finished hand
	// are dropped, and a handed off seat stays a server driven seat for the next
	// hand.
	if(PreviousState == ESessionState::SETTLING && m_Session.State() == ESessionState::LOBBY)
	{
		// The transition itself is logged here: the human facing "hand finished"
		// line goes through SendChatTarget and only lands in the client stdout, so a
		// server side acceptance run would otherwise have no settlement event.
		log_info("doudizhu", "hand finished; winner=%d landlord=%d landlord_won=%d multiplier=%d",
			m_Session.SettleResult().m_WinnerSeat, m_Session.SettleResult().m_LandlordSeat,
			m_Session.SettleResult().m_LandlordWon ? 1 : 0, m_Session.SettleResult().m_PotMultiplier);
		for(int Seat = 0; Seat < m_Session.SeatCount(); Seat++)
		{
			const int ClientId = m_Session.ClientInSeat(Seat);
			if(ClientId < 0)
				continue;
			ReleaseSeatToLobby(ClientId, Seat);
			MoveClientToLobby(ClientId);
			GameServer()->SendChatTarget(ClientId, "doudizhu: hand finished. Click JOIN for the next hand, or SPECTATE to watch.");
		}
		m_BotThink.Reset();
		m_BotRetryTick = -1;
	}

	// The two drivers split the table rather than competing for it: the input
	// driver owns seat 0 and the automatic driver owns seats 1 and 2. They have
	// to run together, because the session only delegates a seat when its
	// deadline expires and never in LOBBY
	// (src/game/server/doudizhu/session.cpp:956-988), so a seat that never
	// presses Ready would keep the table in LOBBY forever.
	if(Config()->m_SvDdzTestAuto)
		AutoPlayForTest();
	if(Config()->m_SvDdzTestInput)
	{
		DriveInputForTest();
		// A client that holds no seat is driven through the lobby flow instead.
		// Both drivers are gated by the same switch but keep separate pacing, so
		// one client can walk LOAD, JOIN and then the table without a stall.
		for(int Client = 0; Client < MAX_CLIENTS; Client++)
		{
			if(GameServer()->m_apPlayers[Client] == nullptr)
				continue;
			DriveLobbyEntryForTest(Client);
		}
	}

	// Server driven seats, for a table that a single human plays alone and for a
	// seat whose client left in the middle of a hand. The fill only happens in
	// LOBBY and never while the acceptance driver is on, so the two mechanisms
	// cannot drive the same seat.
	if(!Config()->m_SvDdzTestAuto)
	{
		FillBots();
		StartHandWhenLobbyReady();
		char aBotError[128] = "";
		DriveBotSeat(aBotError, sizeof(aBotError));
	}

	// The flow of every client has to follow the facts after the session moved:
	// a seat that was just taken or released, a room that just finished loading
	// and a hand that just settled all change what the client has to see.
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		if(GameServer()->m_apPlayers[Client] == nullptr)
			continue;
		RefreshFlow(Client);
	}
	UpdateSeatIdentities();

	// Chat stand-ins: a line waits until every receiver has had the identity of
	// its stand-in snapped, which SnapChatHeads records.
	FlushQueuedChat(Server()->Tick());

	if(Config()->m_SvDdzTestLook)
		SweepLookTargetForTest();

	// A drag belongs to one turn of one phase. When the phase or the acting seat
	// changes, the cursor position that is still held down refers to a table the
	// viewer is no longer sitting at, so the drag ends instead of toggling a card
	// of the new turn.
	if(m_Session.State() != m_LastDragState || m_Session.ActingSeat() != m_LastDragActingSeat)
	{
		for(int Client = 0; Client < MAX_CLIENTS; Client++)
			EndDrag(Client);
		m_LastDragState = m_Session.State();
		m_LastDragActingSeat = m_Session.ActingSeat();
	}
	// `sv_ddz_test_gameover` pulses the game over flag so the stock client
	// records its automatic screenshot. The client only calls
	// AutoScreenshot_Start on the transition into the flag
	// (src/game/client/gameclient.cpp:1973), so the flag is cleared again.
	if(Config()->m_SvDdzTestGameOver)
	{
		const int Period = 6 * 50;
		if(Server()->Tick() % Period == 0)
			m_GameOverTick = Server()->Tick();
		else if(Server()->Tick() % Period == Period / 2)
			m_GameOverTick = -1;
	}

	// Keep every real character on the anchor of its own region. The local
	// character is the only one the client renders, and it has to stay centered
	// so the projection geometry of that region holds. Movement is also
	// neutralised on the input path, this is the second line of defence against
	// drift.
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		if(GameServer()->m_apPlayers[Client] == nullptr)
			continue;
		PlaceCharacter(Client);
	}
}

bool CGameControllerDouDizhu::IsSeatedClient(int ClientId) const
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	const int Seat = m_Session.SeatOfClient(ClientId);
	if(Seat < 0)
		return false;
	return m_Session.Seat(Seat).m_Connected;
}

// Takes a free seat for a client. The seat is only handed out while the table is
// in its lobby and the client has finished loading its resources: taking a seat
// mid hand would move cards between players, and a client that has not loaded the
// skins would see unreadable cards. A seat no client holds and no bot drives is
// preferred, so a joining player never displaces a human; a drive seat the
// default fill created is taken over, because it exists to let one human play
// alone.
//
// A table with no seat to give keeps the client where it is, in the lobby,
// instead of moving it to the spectators, because a spectator has no local
// character and could not click the lobby buttons.
bool CGameControllerDouDizhu::TryJoinTable(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId];
	if(pPlayer == nullptr)
		return false;
	if(IsSeatedClient(ClientId))
		return true;

	if(Config()->m_SvDdzResourceRoom && !m_ResourceRoom.IsReady(ClientId))
	{
		GameServer()->SendChatTarget(ClientId, "doudizhu: click LOAD and let the resource list finish before joining.");
		log_info("doudizhu", "join refused, resources not ready; client_id=%d", ClientId);
		return false;
	}

	if(m_Session.State() != ESessionState::LOBBY)
	{
		GameServer()->SendChatTarget(ClientId, "doudizhu: a hand is in progress. Click SPECTATE to watch, or wait for the next lobby.");
		log_info("doudizhu", "join refused, hand running; client_id=%d state=%s", ClientId, SessionStateName(m_Session.State()));
		return false;
	}

	int Seat = -1;
	for(int Candidate = 0; Candidate < m_Session.SeatCount(); Candidate++)
	{
		if(m_Session.ClientInSeat(Candidate) < 0 && !m_Session.IsBot(Candidate))
		{
			Seat = Candidate;
			break;
		}
	}
	if(Seat < 0)
	{
		for(int Candidate = 0; Candidate < m_Session.SeatCount(); Candidate++)
		{
			if(m_Session.ClientInSeat(Candidate) >= 0)
				continue;
			if(!m_Session.IsBot(Candidate))
				continue;
			// A seat a hand is still running on cannot be handed to a new player:
			// its cards belong to the running hand, not to the chair. An AI seat
			// that a player explicitly switched on is joinable again in the lobby,
			// otherwise a table with one human and two explicit bots would have no
			// way to seat a second human until both bots were toggled by hand.
			if(m_aSeatHandoff[Candidate])
				continue;
			Seat = Candidate;
			break;
		}
	}

	if(Seat < 0)
	{
		GameServer()->SendChatTarget(ClientId, "doudizhu: no free seat. Click SPECTATE to watch.");
		log_info("doudizhu", "join failed, no free seat; client_id=%d state=%s", ClientId, SessionStateName(m_Session.State()));
		return false;
	}

	if(m_Session.IsBot(Seat))
	{
		m_Session.SetBot(Seat, false);
		log_info("doudizhu", "bot retired; seat=%d client_id=%d", Seat, ClientId);
	}
	m_aSeatIsBot[Seat] = false;
	// A client now owns the seat, so a stale "keep this seat empty" choice of the
	// previous lobby must not apply to it.
	m_aBotChoice[Seat] = -1;
	m_aSeatHandoff[Seat] = false;
	m_BotThink.Reset();
	m_BotRetryTick = -1;

	m_Session.SetSeatClient(Seat, ClientId);
	m_Session.SetConnected(Seat, true);
	pPlayer->SetTeam(TEAM_RED, false);

	// TEAM_SUPER makes the client treat every player as a team mate. That keeps
	// the projected avatars and card faces fully opaque instead of rendering
	// them with cl_show_others_alpha, and it stops the client from predicting
	// movement for them, which is what a static table needs.
	Teams().SetForceCharacterTeam(ClientId, TEAM_SUPER);

	m_aLookTargetSeat[Seat] = -1;
	ClearSelection(Seat);
	RefreshSeatIdentity(Seat);
	EndDrag(ClientId);
	m_aFireHeld[ClientId] = false;
	// The seat is not a view: the client now sees the table.
	SetFlow(ClientId, EClientFlow::SEATED);
	PlaceCharacter(ClientId);

	SendStatus(ClientId);

	log_info("doudizhu", "seat assigned; client_id=%d seat=%d", ClientId, Seat);
	return true;
}

void CGameControllerDouDizhu::OnPlayerConnect(CPlayer *pPlayer)
{
	IGameController::OnPlayerConnect(pPlayer);

	const int ClientId = pPlayer->GetCid();
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;

	// A reconnecting client starts from a clean input edge state: an edge left
	// over from the previous connection would fire a click on the first frame.
	EndDrag(ClientId);
	m_aFireHeld[ClientId] = false;
	m_aLastInput[ClientId] = {};
	m_aLookTargetSeat[0] = -1;
	m_ResourceRoom.Clear(ClientId);
	// The press phase of the lobby driver belongs to this connection: a stale
	// half press would otherwise fire on the first frame of the next client that
	// is handed the same id.
	m_aTestLobbyCooldown[ClientId] = 0;
	m_aTestLobbyStep[ClientId] = 0;
	m_aSpectateReturn[ClientId] = doudizhu::ERegion::LOBBY;
	for(int Head = 0; Head < CVisualId::CHAT_HEADS; Head++)
	{
		m_aChatHeadId[ClientId][Head] = -1;
		m_aChatHeadTick[ClientId][Head] = -1;
	}
	for(int Index = 0; Index < MAX_QUEUED_CHATS; Index++)
	{
		m_aQueuedChat[Index].m_aPending[ClientId] = false;
		m_aQueuedChat[Index].m_aSent[ClientId] = true;
	}

	if(Server()->IsSixup(ClientId))
	{
		pPlayer->SetTeam(TEAM_SPECTATORS, false);
		GameServer()->SendChatTarget(ClientId, "doudizhu currently requires a DDNet 0.6 client.");
		return;
	}

	// The table projects more objects than an old client can address. A client
	// that does not support the server maximum would read those ids as other
	// players, so it watches instead of taking a seat.
	if(!Server()->ClientSupportsServerMaxClients(ClientId))
	{
		pPlayer->SetTeam(TEAM_SPECTATORS, false);
		GameServer()->SendChatTarget(ClientId, "doudizhu needs a DDNet client that supports 128 players.");
		log_info("doudizhu", "client rejected, no 128 player support; client_id=%d", ClientId);
		return;
	}

	// The lobby keeps the client in the game, not on the spectator team. A
	// spectator has no local character, and the client only draws its own tee
	// from that character, so the client would have nothing to aim from and no
	// cursor to press the lobby buttons with.
	pPlayer->SetTeam(TEAM_RED, false);
	Teams().SetForceCharacterTeam(ClientId, TEAM_SUPER);

	if(!Config()->m_SvDdzResourceRoom)
	{
		// Without the room there is nothing to load, so the client goes straight to
		// the lobby. It takes a seat only when the table is still open; otherwise it
		// stays in the lobby with the SPECTATE button, which is the one view that
		// works without a seat.
		m_ResourceRoom.ForceReady(ClientId);
		SetFlow(ClientId, EClientFlow::LOBBY);
		PlaceCharacter(ClientId);
		TryJoinTable(ClientId);
		return;
	}

	SetFlow(ClientId, EClientFlow::RESOURCE);
	PlaceCharacter(ClientId);
	GameServer()->SendChatTarget(ClientId, "doudizhu: click LOAD to fetch every table resource, then JOIN to take a seat.");
	log_info("doudizhu", "resource room enter; client_id=%d", ClientId);
}

void CGameControllerDouDizhu::OnPlayerDisconnect(CPlayer *pPlayer, const char *pReason)
{
	const int ClientId = pPlayer->GetCid();
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
	{
		IGameController::OnPlayerDisconnect(pPlayer, pReason);
		return;
	}

	// A seat that a client leaves mid hand is finished by the server, so the
	// remaining players keep a running table. The handoff keeps the hand, the seat
	// number and the turn clock, and the controller drives the seat from then on.
	const int Seat = m_Session.SeatOfClient(ClientId);
	if(Seat >= 0)
		HandOffSeat(ClientId, Seat);

	// The loading state and the flow belong to the connection.
	m_ResourceRoom.Clear(ClientId);
	m_aTestLobbyCooldown[ClientId] = 0;
	m_aTestLobbyStep[ClientId] = 0;
	SetFlow(ClientId, EClientFlow::LOBBY);
	m_aSpectateReturn[ClientId] = doudizhu::ERegion::LOBBY;
	for(int Head = 0; Head < CVisualId::CHAT_HEADS; Head++)
	{
		m_aChatHeadId[ClientId][Head] = -1;
		m_aChatHeadTick[ClientId][Head] = -1;
	}
	// A message that is still waiting for this receiver cannot be delivered any
	// more; marking it served keeps the slot FIFO moving.
	for(int Index = 0; Index < MAX_QUEUED_CHATS; Index++)
	{
		m_aQueuedChat[Index].m_aPending[ClientId] = false;
		m_aQueuedChat[Index].m_aSent[ClientId] = true;
	}

	// A drag that outlives its client would toggle a card of the next player at
	// the first frame of the next hand.
	EndDrag(ClientId);
	m_aFireHeld[ClientId] = false;
	m_aLastInput[ClientId] = {};

	Teams().SetForceCharacterTeam(ClientId, TEAM_FLOCK);

	IGameController::OnPlayerDisconnect(pPlayer, pReason);
}

void CGameControllerDouDizhu::OnCharacterSpawn(CCharacter *pChr)
{
	IGameController::OnCharacterSpawn(pChr);

	CPlayer *pPlayer = pChr->GetPlayer();
	const int ClientId = pPlayer != nullptr ? pPlayer->GetCid() : -1;
	pChr->SetPosition(ClientOrigin(ClientId));
	pChr->SetVelocity(vec2(0.0f, 0.0f));
	pChr->SetCollisionDisabled(true);
	pChr->SetHookHitDisabled(true);
	pChr->SetHammerHitDisabled(true);
	pChr->SetShotgunHitDisabled(true);
	pChr->SetGrenadeHitDisabled(true);
	pChr->SetLaserHitDisabled(true);
	pChr->SetInvincible(true);
	pChr->SetWeapon(WEAPON_HAMMER);
}

bool CGameControllerDouDizhu::CanSpawn(int Team, vec2 *pOutPos, int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	if(Server()->IsSixup(ClientId))
		return false;
	if(!Server()->ClientSupportsServerMaxClients(ClientId))
		return false;
	// Every accepted client keeps a character at the anchor of its own region: it
	// is the tee the client draws in the screen centre and aims from, so the
	// buttons of that region are only reachable while it exists.
	if(pOutPos != nullptr)
		*pOutPos = ClientOrigin(ClientId);
	return true;
}

// The kill key. On the table it means "leave the seat": the hand is finished by
// the server on that seat, and the player returns to the lobby. A spectator
// leaves the spectator view, and a client that is already in the lobby or the
// resource room is only put back on the anchor of its region, so a kill can never
// be used to escape the flow or to drop out of the world.
bool CGameControllerDouDizhu::OnPlayerKill(CPlayer *pPlayer, int Weapon)
{
	if(pPlayer == nullptr || Weapon != WEAPON_SELF)
		return false;
	const int ClientId = pPlayer->GetCid();
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	if(Server()->IsSixup(ClientId) || !Server()->ClientSupportsServerMaxClients(ClientId))
		return false;

	const int Seat = m_Session.SeatOfClient(ClientId);
	if(Seat >= 0)
	{
		HandOffSeat(ClientId, Seat);
		MoveClientToLobby(ClientId);
		GameServer()->SendChatTarget(ClientId, "doudizhu: you left the seat. The server finishes this hand for you.");
		return true;
	}
	if(m_aFlow[ClientId] == EClientFlow::SPECTATOR)
	{
		m_aSpectateReturn[ClientId] = doudizhu::ERegion::LOBBY;
		SetFlow(ClientId, EClientFlow::LOBBY);
		PlaceCharacter(ClientId);
		GameServer()->SendChatTarget(ClientId, "doudizhu: you left the spectator view.");
		return true;
	}
	// Already outside a seat and not spectating: the kill is consumed so a client
	// cannot use it to bypass the flow, and the tee is put back on its anchor.
	PlaceCharacter(ClientId);
	return true;
}

int CGameControllerDouDizhu::GetAutoTeam(int NotThisId)
{
	// The return value is passed straight to CPlayer::SetTeam, so it must be a
	// team and not a seat index. The seats live in the session, not in the team
	// field; all three seats share TEAM_RED.
	(void)NotThisId;
	return TEAM_RED;
}

bool CGameControllerDouDizhu::CanJoinTeam(int Team, int NotThisId, char *pErrorReason, int ErrorReasonSize)
{
	if(NotThisId < 0 || NotThisId >= MAX_CLIENTS)
		return false;

	if(Team == TEAM_SPECTATORS)
		return true;

	if(IsSeatedClient(NotThisId))
	{
		if(pErrorReason != nullptr && ErrorReasonSize > 0)
			str_copy(pErrorReason, "A seated player cannot change team.", ErrorReasonSize);
		return false;
	}

	if(pErrorReason != nullptr && ErrorReasonSize > 0)
		str_copy(pErrorReason, "Spectate to watch. Seats are assigned when you connect.", ErrorReasonSize);
	return false;
}

int CGameControllerDouDizhu::SnapPlayerScore(int SnappingClient, CPlayer *pPlayer)
{
	(void)SnappingClient;
	if(pPlayer == nullptr)
		return 0;
	const int Seat = m_Session.SeatOfClient(pPlayer->GetCid());
	if(Seat < 0)
		return 0;
	return m_Session.Seat(Seat).m_Score;
}

bool CGameControllerDouDizhu::SnapPlayer(int SnappingClient, CPlayer *pPlayer) const
{
	if(SnappingClient < 0)
		return true;
	if(Server()->IsSixup(SnappingClient))
		return true;
	if(pPlayer == nullptr)
		return true;
	if(pPlayer->GetCid() == SnappingClient)
		return true;
	return false;
}

bool CGameControllerDouDizhu::SnapCharacter(int SnappingClient, CCharacter *pCharacter) const
{
	if(SnappingClient < 0)
		return true;
	if(Server()->IsSixup(SnappingClient))
		return true;
	if(pCharacter == nullptr || pCharacter->GetPlayer() == nullptr)
		return true;
	if(pCharacter->GetPlayer()->GetCid() == SnappingClient)
		return true;
	return false;
}

void CGameControllerDouDizhu::ModifyCharacterSnapshot(int SnappingClient, CCharacter *pCharacter, CNetObj_Character *pStock, CNetObj_DDNetCharacter *pDDNet)
{
	(void)SnappingClient;
	// The hammer is the only visible weapon the client draws, and it covers the
	// card face the tee is standing on. Hiding it in the snapshot leaves the
	// simulation state untouched.
	if(pStock != nullptr)
		pStock->m_Weapon = -1;

	if(pDDNet == nullptr)
		return;

	// A freeze window is the only progress bar the stock client can draw without
	// a custom HUD. The window is written as a display value: the character is
	// not actually frozen, so movement and input keep working.
	int Seat = -1;
	if(pCharacter != nullptr && pCharacter->GetPlayer() != nullptr)
		Seat = m_Session.SeatOfClient(pCharacter->GetPlayer()->GetCid());
	if(Seat >= 0 && Seat < MAX_SEATS)
	{
		pDDNet->m_FreezeStart = m_aFreezeStart[Seat];
		pDDNet->m_FreezeEnd = m_aFreezeEnd[Seat];
	}
	else
	{
		pDDNet->m_FreezeStart = 0;
		pDDNet->m_FreezeEnd = 0;
	}
	// m_JumpedTotal != -1 is what makes the client take the eye direction from
	// the target fields, which the table needs for the seat avatars.
	pDDNet->m_JumpedTotal = 0;
}

int CGameControllerDouDizhu::GameInfoFlags2() const
{
	// Without this flag the client replaces the skin of every tee that reports a
	// freeze timer with the ninja skin (src/game/client/components/players.cpp),
	// which would erase the card face the tee is standing on.
	return GAMEINFOFLAG2_NO_SKIN_CHANGE_FOR_FROZEN;
}

void CGameControllerDouDizhu::UpdateProjectionInput(int ViewerSeat)
{
	// Every rebuild starts from the table view. The resource, lobby and spectator
	// flags belong to the non table views, which build their input separately, so a
	// stale flag can never survive a seat change.
	m_ProjectionInput.m_SeatCount = m_Session.SeatCount();
	m_ProjectionInput.m_ResourceRoomVisible = false;
	m_ProjectionInput.m_LobbyVisible = false;
	m_ProjectionInput.m_SpectatorView = false;
	m_ProjectionInput.m_ResourceVisible = 0;
	m_ProjectionInput.m_ResourceSettled = 0;
	m_ProjectionInput.m_ResourceElapsed = 0;
	m_ProjectionInput.m_ActingSeat = m_Session.ActingSeat();
	m_ProjectionInput.m_pLastPlayCards = &m_Session.LastPlay().m_Cards;
	m_ProjectionInput.m_LastPlaySeat = m_Session.LastPlaySeat();
	m_ProjectionInput.m_LastPlayTick = m_Session.LastPlayTick();
	m_ProjectionInput.m_SessionTick = m_Session.TickCount();
	m_ProjectionInput.m_StateStartTick = m_Session.StateStartTick();
	m_ProjectionInput.m_pLookTargetSeat = m_aLookTargetSeat;
	m_ProjectionInput.m_pSelected = ViewerSeat >= 0 && ViewerSeat < MAX_SEATS ? m_aSelected[ViewerSeat] : nullptr;
	m_ProjectionInput.m_SelectedCount = ViewerSeat >= 0 && ViewerSeat < MAX_SEATS ? m_aSelectedCount[ViewerSeat] : 0;
	m_ProjectionInput.m_VisibleHandCards = VISIBLE_HAND_CARDS;
	m_ProjectionInput.m_ViewerActs = ViewerSeat >= 0 && m_Session.ActingSeat() == ViewerSeat;

	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_ProjectionInput.m_aFreezeStart[Seat] = m_aFreezeStart[Seat];
		m_ProjectionInput.m_aFreezeEnd[Seat] = m_aFreezeEnd[Seat];
	}

	for(int Button = 0; Button < NUM_BUTTON_SLOTS; Button++)
	{
		m_ProjectionInput.m_aButtons[Button] = false;
		m_ProjectionInput.m_apButtonNames[Button] = nullptr;
	}

	for(int Relative = 0; Relative < MAX_SEATS; Relative++)
		m_ProjectionInput.m_aAvatarId[Relative] = -1;

	// The AI switches of the table are gone: switching a seat is a lobby action,
	// because a seat with cards in play cannot change owner. The lobby thumbnail
	// offers the switches instead.
	m_ProjectionInput.m_SeatTogglesEnabled = false;
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_ProjectionInput.m_aSeatToggleVisible[Seat] = false;
		m_ProjectionInput.m_aSeatBotChoices[Seat] = false;
	}

	if(ViewerSeat >= 0)
	{
		// Relative seat 0 is the viewer's own tee. The stock client keeps that one
		// on the real path, because it derives the eye angle from its own input and
		// resends its name and skin when the local id changes. Every other seat is a
		// projected object with a reserved slot: SnapPlayer and SnapCharacter
		// suppress the real object, so reusing a real client id here would replace
		// that player's own client information with an avatar.
		m_ProjectionInput.m_aAvatarId[0] = m_Session.ClientInSeat(ViewerSeat);
		for(int Relative = 1; Relative < m_Session.SeatCount(); Relative++)
		{
			const int Seat = (ViewerSeat + Relative) % m_Session.SeatCount();
			m_ProjectionInput.m_aAvatarId[Relative] = m_aVisualId[CVisualId::Avatar(Seat)];
		}
	}
	else
	{
		// A viewer without a seat gets the public table, so every seat avatar is a
		// projected object with a reserved slot. The spectator view is the only
		// non seated view that shows the table; the lobby and the resource room build
		// their own input and never reach this point with a client id.
		for(int Seat = 0; Seat < m_Session.SeatCount(); Seat++)
			m_ProjectionInput.m_aAvatarId[Seat] = m_aVisualId[CVisualId::Avatar(Seat)];
	}

	if(ViewerSeat < 0)
		return;

	const bool ViewerActs = m_Session.ActingSeat() == ViewerSeat;
	const CSeatState &ViewerState = m_Session.Seat(ViewerSeat);

	// The labels are short ASCII strings: they travel in a client name field
	// that cannot hold multi byte text.
	switch(m_Session.State())
	{
	case ESessionState::LOBBY:
		if(!ViewerState.m_Ready)
		{
			m_ProjectionInput.m_aButtons[BUTTON_SLOT_1] = true;
			m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_1] = "Ready";
		}
		break;
	case ESessionState::BIDDING:
		if(ViewerActs)
		{
			// Fixed slot per bid value. The slots never move between phases or
			// between turns, so a player who remembers a position always hits the
			// same meaning: slot 0 is 1, slot 1 is 2, slot 2 is 3, slot 3 is pass.
			const int Highest = m_Session.HighestBid();
			static const char *const s_apBidLabels[3] = {"Bid1", "Bid2", "Bid3"};
			for(int Value = 1; Value <= 3; Value++)
			{
				if(Value <= Highest)
					continue;
				m_ProjectionInput.m_aButtons[Value - 1] = true;
				m_ProjectionInput.m_apButtonNames[Value - 1] = s_apBidLabels[Value - 1];
			}
			m_ProjectionInput.m_aButtons[BUTTON_SLOT_3] = true;
			m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_3] = "NoBid";
		}
		break;
	case ESessionState::ROBBING:
		if(ViewerActs)
		{
			m_ProjectionInput.m_aButtons[BUTTON_SLOT_1] = true;
			m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_1] = "Rob";
			m_ProjectionInput.m_aButtons[BUTTON_SLOT_2] = true;
			m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_2] = "NoRob";
		}
		break;
	case ESessionState::REVEAL:
		if(ViewerActs)
		{
			m_ProjectionInput.m_aButtons[BUTTON_SLOT_0] = true;
			m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_0] = "Show";
			m_ProjectionInput.m_aButtons[BUTTON_SLOT_1] = true;
			m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_1] = "NoShow";
		}
		break;
	case ESessionState::PLAYING:
		if(ViewerActs)
		{
			m_ProjectionInput.m_aButtons[BUTTON_SLOT_0] = true;
			m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_0] = "Play";
			if(!m_Session.IsRoundOpen())
			{
				m_ProjectionInput.m_aButtons[BUTTON_SLOT_1] = true;
				m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_1] = "Pass";
			}
			if(m_Session.CanDouble(ViewerSeat))
			{
				m_ProjectionInput.m_aButtons[BUTTON_SLOT_2] = true;
				m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_2] = "Double";
			}
		}
		break;
	default:
		break;
	}
}

// Fills the projection input for a viewer without a seat. The three views such a
// client can have are the resource room, the lobby and the spectator view; all
// three are per viewer, and none of them writes session state except the one
// explicit button press that the input path handles afterwards.
void CGameControllerDouDizhu::UpdateLobbyProjectionInput(int ViewerSeat, int ClientId)
{
	(void)ViewerSeat;
	const bool Valid = ClientId >= 0 && ClientId < MAX_CLIENTS;
	const EClientFlow Flow = Valid ? m_aFlow[ClientId] : EClientFlow::LOBBY;
	const bool InRoom = Valid && Flow == EClientFlow::RESOURCE && Config()->m_SvDdzResourceRoom;
	m_ProjectionInput.m_SeatCount = m_Session.SeatCount();
	m_ProjectionInput.m_ResourceRoomVisible = InRoom;
	m_ProjectionInput.m_LobbyVisible = Valid && Flow == EClientFlow::LOBBY;
	m_ProjectionInput.m_SpectatorView = Valid && Flow == EClientFlow::SPECTATOR;
	if(InRoom)
	{
		// The list is timed by the server clock, not by the session clock: a client
		// can watch the room fill up while the table is in any phase, so the two
		// clocks have nothing to do with each other.
		const int Now = Server()->Tick();
		m_ProjectionInput.m_ResourceVisible = m_ResourceRoom.VisibleCount(ClientId, Now);
		m_ProjectionInput.m_ResourceSettled = m_ResourceRoom.SettledCount(ClientId, Now);
		const int Start = m_ResourceRoom.LoadingStartTick(ClientId);
		m_ProjectionInput.m_ResourceElapsed = Start >= 0 ? std::max(0, Now - Start) : 0;
	}
	else
	{
		m_ProjectionInput.m_ResourceVisible = 0;
		m_ProjectionInput.m_ResourceSettled = 0;
		m_ProjectionInput.m_ResourceElapsed = 0;
	}
	// Neither view belongs to a seat, so every seat bound field is cleared rather
	// than left over from the last table build.
	m_ProjectionInput.m_ActingSeat = -1;
	m_ProjectionInput.m_pLastPlayCards = nullptr;
	m_ProjectionInput.m_LastPlaySeat = -1;
	m_ProjectionInput.m_LastPlayTick = -1;
	m_ProjectionInput.m_pSelected = nullptr;
	m_ProjectionInput.m_SelectedCount = 0;
	m_ProjectionInput.m_ViewerActs = false;
	m_ProjectionInput.m_SeatTogglesEnabled = false;
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_ProjectionInput.m_aFreezeStart[Seat] = 0;
		m_ProjectionInput.m_aFreezeEnd[Seat] = 0;
		m_ProjectionInput.m_aSeatToggleVisible[Seat] = false;
		m_ProjectionInput.m_aSeatBotChoices[Seat] = false;
	}
	for(int Relative = 0; Relative < MAX_SEATS; Relative++)
		m_ProjectionInput.m_aAvatarId[Relative] = -1;
	for(int Button = 0; Button < NUM_BUTTON_SLOTS; Button++)
	{
		m_ProjectionInput.m_aButtons[Button] = false;
		m_ProjectionInput.m_apButtonNames[Button] = nullptr;
	}

	if(InRoom)
	{
		// LOAD is the only action of the room, and it exists only before the list
		// has started: a second press can neither restart nor skip the reveal.
		if(m_ResourceRoom.Phase(ClientId) == doudizhu::EResourcePhase::PENDING)
		{
			m_ProjectionInput.m_aButtons[BUTTON_SLOT_1] = true;
			m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_1] = "Load";
		}
		return;
	}

	// The lobby offers the two ways out of it: JOIN while the table is open, and
	// SPECTATE always. Neither is offered in the spectator view, which has LEAVE
	// as its only button and is filled by UpdateSpectatorProjectionInput.
	if(Valid && CanJoinTable())
	{
		m_ProjectionInput.m_aButtons[BUTTON_SLOT_1] = true;
		m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_1] = "Join";
	}
	m_ProjectionInput.m_aButtons[BUTTON_SLOT_2] = true;
	m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_2] = "Spectate";

	// AI switches above the thumbnail seats. A seat a client holds belongs to
	// that client, and a seat that a running hand was handed off to still carries
	// cards, so only a genuinely free seat is switchable.
	m_ProjectionInput.m_SeatTogglesEnabled = m_Session.State() == ESessionState::LOBBY;
	if(m_ProjectionInput.m_SeatTogglesEnabled)
	{
		for(int Seat = 0; Seat < m_Session.SeatCount(); Seat++)
		{
			if(m_Session.ClientInSeat(Seat) >= 0)
				continue;
			if(m_aSeatHandoff[Seat])
				continue;
			m_ProjectionInput.m_aSeatToggleVisible[Seat] = true;
			m_ProjectionInput.m_aSeatBotChoices[Seat] = m_Session.IsBot(Seat);
		}
	}
}

// Fills the projection input for a spectator: the public table, every seat as a
// card back fan, the public play of the current round and the LEAVE button.
void CGameControllerDouDizhu::UpdateSpectatorProjectionInput(int ClientId)
{
	UpdateLobbyProjectionInput(-1, ClientId);
	m_ProjectionInput.m_LobbyVisible = false;
	m_ProjectionInput.m_SpectatorView = true;
	m_ProjectionInput.m_SeatTogglesEnabled = false;
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
		m_ProjectionInput.m_aSeatToggleVisible[Seat] = false;

	// A spectator sees the table's public information: the current play, how many
	// cards each seat holds and who has to act. No hand of any seat is read.
	const int SeatCount = m_Session.SeatCount();
	m_ProjectionInput.m_ActingSeat = m_Session.ActingSeat();
	m_ProjectionInput.m_pLastPlayCards = &m_Session.LastPlay().m_Cards;
	m_ProjectionInput.m_LastPlaySeat = m_Session.LastPlaySeat();
	m_ProjectionInput.m_LastPlayTick = m_Session.LastPlayTick();
	m_ProjectionInput.m_SessionTick = m_Session.TickCount();
	m_ProjectionInput.m_StateStartTick = m_Session.StateStartTick();
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_ProjectionInput.m_aFreezeStart[Seat] = m_aFreezeStart[Seat];
		m_ProjectionInput.m_aFreezeEnd[Seat] = m_aFreezeEnd[Seat];
	}
	for(int Seat = 0; Seat < SeatCount; Seat++)
		m_ProjectionInput.m_aAvatarId[Seat] = m_aVisualId[CVisualId::Avatar(Seat)];

	for(int Button = 0; Button < NUM_BUTTON_SLOTS; Button++)
	{
		m_ProjectionInput.m_aButtons[Button] = false;
		m_ProjectionInput.m_apButtonNames[Button] = nullptr;
	}
	m_ProjectionInput.m_aButtons[BUTTON_SLOT_1] = true;
	m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_1] = "Leave";
}

// Thin dispatch: the lobby, resource and spectator views all press the same
// buttons through the same raw input path, so there is nothing to special case.
bool CGameControllerDouDizhu::HandleSpectatorInput(int ClientId, CNetObj_PlayerInput *pInput)
{
	return HandleLobbyInput(ClientId, pInput);
}

// Acceptance driver for the views outside the table. It finds the one button the
// current view offers and presses it with the same three frames a client would
// send, so LOAD, JOIN, SPECTATE and LEAVE all go through the real hit test and
// dispatch. The cooldown is separate from the in-table driver because this one
// runs while no seat is held.
void CGameControllerDouDizhu::DriveLobbyEntryForTest(int ClientId)
{
	constexpr int STEP_COOLDOWN = 8;

	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(GameServer()->m_apPlayers[ClientId] == nullptr)
		return;
	if(IsSeatedClient(ClientId))
	{
		m_aTestLobbyStep[ClientId] = 0;
		return;
	}
	// Each client keeps its own press phase. A shared pair meant the client that
	// ran first in the loop held the cooldown for everyone, so a second probe
	// client could sit in the resource room forever without ever pressing LOAD.
	int &Cooldown = m_aTestLobbyCooldown[ClientId];
	int &Step = m_aTestLobbyStep[ClientId];
	if(Cooldown > 0)
	{
		Cooldown--;
		return;
	}

	// The button labels come from the real projection input of this view, and the
	// ids come from the same per viewer map a snapshot would use.
	UpdateVisualIds(ClientId);
	const EClientFlow Flow = m_aFlow[ClientId];
	if(Flow == EClientFlow::SPECTATOR)
		UpdateSpectatorProjectionInput(ClientId);
	else
		UpdateLobbyProjectionInput(-1, ClientId);

	// The flow the client should move on to, in the order the room expects. A
	// button that is not offered is skipped rather than forced.
	const char *pWanted = nullptr;
	if(Flow == EClientFlow::RESOURCE)
		pWanted = "Load";
	else if(Flow == EClientFlow::LOBBY)
		pWanted = CanJoinTable() ? "Join" : "Spectate";
	else
		pWanted = "Leave";

	int ButtonSlot = -1;
	for(int Slot = 0; Slot < NUM_BUTTON_SLOTS; Slot++)
	{
		if(!m_ProjectionInput.m_aButtons[Slot] || m_ProjectionInput.m_apButtonNames[Slot] == nullptr)
			continue;
		if(str_comp(m_ProjectionInput.m_apButtonNames[Slot], pWanted) != 0)
			continue;
		ButtonSlot = Slot;
		break;
	}
	if(ButtonSlot < 0)
	{
		Step = 0;
		Cooldown = STEP_COOLDOWN;
		return;
	}

	float TargetX = 0.0f, TargetY = 0.0f;
	CLayout::ButtonOffset(ButtonSlot, &TargetX, &TargetY);

	CNetObj_PlayerInput Input = {};
	Input.m_TargetX = round_to_int(TargetX);
	Input.m_TargetY = round_to_int(TargetY);
	Input.m_Fire = Step == 1 ? 1 : 0;
	HandleDirectInput(ClientId, &Input);

	log_info("doudizhu-test", "lobby input step=%d client_id=%d flow=%d action=%s button=%d",
		Step, ClientId, static_cast<int>(Flow), pWanted, ButtonSlot);

	Step++;
	if(Step >= 3)
	{
		Step = 0;
		// The view or the seat changed, so the next dump is worth having.
		m_aTestProjectionLastTick[ClientId + 1] = -1000;
	}
	Cooldown = STEP_COOLDOWN;
}

bool CGameControllerDouDizhu::TryPressRoomButton(int ClientId, const vec2 &ViewerRelativeTarget)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	const EClientFlow Flow = m_aFlow[ClientId];
	if(Flow == EClientFlow::SPECTATOR)
		UpdateSpectatorProjectionInput(ClientId);
	else
		UpdateLobbyProjectionInput(-1, ClientId);

	// The AI switch of the thumbnail sits above a seat, away from the button row,
	// and is checked first so a press near an avatar never also presses a button.
	const int ToggledSeat = HitTestLobbyToggle(m_ProjectionInput, m_Session.SeatCount(), ViewerRelativeTarget.x, ViewerRelativeTarget.y);
	if(ToggledSeat >= 0)
	{
		ToggleSeatBot(-1, ToggledSeat);
		return true;
	}

	const int Button = HitTestButton(m_ProjectionInput, ViewerRelativeTarget.x, ViewerRelativeTarget.y);
	if(Button < 0)
		return false;
	const char *pLabel = m_ProjectionInput.m_apButtonNames[Button];
	if(pLabel == nullptr)
		return false;
	if(str_comp(pLabel, "Load") == 0)
		StartResourceLoading(ClientId);
	else if(str_comp(pLabel, "Join") == 0)
		TryJoinTable(ClientId);
	else if(str_comp(pLabel, "Spectate") == 0)
		EnterSpectator(ClientId);
	else if(str_comp(pLabel, "Leave") == 0)
	{
		m_aSpectateReturn[ClientId] = doudizhu::ERegion::LOBBY;
		SetFlow(ClientId, EClientFlow::LOBBY);
		PlaceCharacter(ClientId);
		GameServer()->SendChatTarget(ClientId, "doudizhu: back in the lobby.");
		log_info("doudizhu", "spectator leave; client_id=%d", ClientId);
	}
	else
		return false;
	return true;
}

// The lobby, the resource room and the spectator view have no selectable cards,
// so the raw input is only a cursor and a fire edge. Jump and movement are
// dropped on purpose: a client that has not taken a seat must not be able to
// ready itself, select a card or walk.
bool CGameControllerDouDizhu::HandleLobbyInput(int ClientId, CNetObj_PlayerInput *pInput)
{
	if(pInput == nullptr)
		return false;
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	if(GameServer()->m_apPlayers[ClientId] == nullptr)
		return false;
	if(IsSeatedClient(ClientId))
		return false;

	if(HasUiFocus(pInput->m_PlayerFlags))
	{
		EndDrag(ClientId);
		m_aFireHeld[ClientId] = false;
		ClearMovementInput(pInput);
		m_aLastInput[ClientId] = *pInput;
		return true;
	}

	const CNetObj_PlayerInput Previous = m_aLastInput[ClientId];
	const bool FirePressed = CountInput(Previous.m_Fire, pInput->m_Fire).m_Presses > 0;
	// Cache the raw input before it is neutralised: the cursor position is read
	// from here, because the player object does not expose its last raw input.
	m_aLastInput[ClientId] = *pInput;

	if(FirePressed)
	{
		const vec2 ViewerTarget = ViewerRelativeTarget(ClientId);
		TryPressRoomButton(ClientId, ViewerTarget);
	}

	EndDrag(ClientId);
	m_aFireHeld[ClientId] = false;
	ClearMovementInput(pInput);
	return true;
}

// Stock receive condition of one client, mirrored from CGameContext::SendChat so
// the routed path and the broadcast never disagree about who gets a line.
bool CGameControllerDouDizhu::ReceivesChat(int ReceiverClientId, int Team, int VersionFlags) const
{
	if(ReceiverClientId < 0 || ReceiverClientId >= MAX_CLIENTS)
		return false;
	CPlayer *pPlayer = GameServer()->m_apPlayers[ReceiverClientId];
	if(pPlayer == nullptr)
		return false;
	const bool VersionOk = (Server()->IsSixup(ReceiverClientId) && (VersionFlags & CGameContext::FLAG_SIXUP)) ||
				       (!Server()->IsSixup(ReceiverClientId) && (VersionFlags & CGameContext::FLAG_SIX));
	if(!VersionOk)
		return false;
	if(Team == TEAM_ALL)
		return !pPlayer->m_DND;
	if(Team == TEAM_SPECTATORS)
		return pPlayer->GetTeam() == TEAM_SPECTATORS;
	return GameServer()->m_pController->Teams().m_Core.Team(ReceiverClientId) == Team &&
		pPlayer->GetTeam() != TEAM_SPECTATORS;
}

// Captures name, clan, country and tee of the speaker once, at queue time. The
// snapshot of the stand-in is then built from this copy, so the identity cannot
// drift if the speaker changes skin or disconnects while the line waits.
void CGameControllerDouDizhu::CaptureMessageIdentity(CQueuedChat &Message)
{
	const int ClientId = Message.m_SpeakerClientId;
	Message.m_Identity = doudizhu::CVisualIdentity{};
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId];
	if(pPlayer == nullptr)
		return;
	doudizhu::CVisualIdentity &Identity = Message.m_Identity;
	Identity.m_Valid = true;
	str_copy(Identity.m_aName, Server()->ClientName(ClientId), sizeof(Identity.m_aName));
	str_copy(Identity.m_aClan, Server()->ClientClan(ClientId), sizeof(Identity.m_aClan));
	Identity.m_Country = Server()->ClientCountry(ClientId);
	const CTeeInfo &Tee = pPlayer->TeeInfos();
	str_copy(Identity.m_aSkin, Tee.m_aSkinName[0] != '\0' ? Tee.m_aSkinName : "default", sizeof(Identity.m_aSkin));
	Identity.m_UseCustomColor = Tee.m_UseCustomColor ? 1 : 0;
	Identity.m_ColorBody = Tee.m_ColorBody;
	Identity.m_ColorFeet = Tee.m_ColorFeet;
}

// Returns false when no queue entry is free. The caller then has to use the
// stock broadcast, which still delivers the text but without the stand-in
// identity; losing the line entirely would be worse.
bool CGameControllerDouDizhu::QueueChat(int ChatterClientId, int Team, const char *pText, int VersionFlags, const bool *pProxy)
{
	int Entry = -1;
	for(int Index = 0; Index < MAX_QUEUED_CHATS; Index++)
	{
		if(!m_aQueuedChat[Index].m_Active)
		{
			Entry = Index;
			break;
		}
	}
	if(Entry < 0)
		return false;

	CQueuedChat &Message = m_aQueuedChat[Entry];
	Message = CQueuedChat{};
	Message.m_Active = true;
	Message.m_Sequence = m_QueuedChatSequence++;
	Message.m_SpeakerClientId = ChatterClientId;
	Message.m_Team = Team;
	Message.m_VersionFlags = VersionFlags;
	Message.m_QueuedTick = Server()->Tick();
	Message.m_Slot = Message.m_Sequence % doudizhu::CVisualId::CHAT_HEADS;
	str_copy(Message.m_aText, pText, sizeof(Message.m_aText));
	CaptureMessageIdentity(Message);

	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		const bool Proxied = pProxy != nullptr && pProxy[Client];
		Message.m_aPending[Client] = Proxied;
		Message.m_aSent[Client] = !Proxied;
	}
	// Only with the acceptance dump enabled: without a line saying a line was queued
	// with a stand-in, a run cannot tell "delivered under a projected identity" from
	// "dropped before any snapshot carried the identity". Default builds stay quiet.
	if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
	{
		int Proxies = 0;
		for(int Client = 0; Client < MAX_CLIENTS; Client++)
			Proxies += Message.m_aPending[Client] ? 1 : 0;
		log_info("doudizhu-test", "chat queued; sender=%d slot=%d seq=%d proxies=%d",
			ChatterClientId, Message.m_Slot, Message.m_Sequence, Proxies);
	}
	return true;
}

// Splits a chat line into the receivers that can see the real speaker object and
// those that need a stand-in. Returns false when the stock broadcast can serve
// every receiver, so the controller only takes over when it has to.
bool CGameControllerDouDizhu::RouteChat(int ChatterClientId, int Team, const char *pText, int VersionFlags)
{
	if(ChatterClientId < 0 || ChatterClientId >= MAX_CLIENTS || pText == nullptr)
		return false;
	CPlayer *pChatter = GameServer()->m_apPlayers[ChatterClientId];
	if(pChatter == nullptr)
		return false;

	bool aProxy[MAX_CLIENTS] = {};
	bool AnyProxy = false;
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		if(Client == ChatterClientId)
			continue;
		if(!ReceivesChat(Client, Team, VersionFlags))
			continue;
		// SnapPlayer is exactly the question the snapshot answers: true means the
		// receiver is sent the real player object, false means it was suppressed
		// and a message with the real id would be dropped by the client.
		if(SnapPlayer(Client, pChatter))
			continue;
		aProxy[Client] = true;
		AnyProxy = true;
	}
	if(!AnyProxy)
		return false;
	if(!QueueChat(ChatterClientId, Team, pText, VersionFlags, aProxy))
		return false;

	// Demo recording keeps the real author, like the stock path does, so the
	// recording stays readable and never mentions a stand-in id.
	CNetMsg_Sv_Chat Message;
	Message.m_Team = Team == TEAM_ALL ? 0 : 1;
	Message.m_ClientId = ChatterClientId;
	Message.m_pMessage = pText;
	if(g_Config.m_SvDemoChat)
		Server()->SendPackMsg(&Message, MSGFLAG_NOSEND, SERVER_DEMO_CLIENT);

	// Receivers that render the real speaker get the line right away; only the
	// suppressed ones wait for their stand-in.
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		if(aProxy[Client] || Client == ChatterClientId)
			continue;
		if(!ReceivesChat(Client, Team, VersionFlags))
			continue;
		Server()->SendPackMsg(&Message, MSGFLAG_VITAL | MSGFLAG_NORECORD, Client);
	}
	// The sender's own echo always uses its real id: its own snapshot is not
	// suppressed, so the client has the matching client info.
	Server()->SendPackMsg(&Message, MSGFLAG_VITAL | MSGFLAG_NORECORD, ChatterClientId);
	return true;
}

// Identity of a chat stand-in: client info and player info only. A character
// object would draw a tee somewhere in the world, and a chat line only needs a
// name, a skin and an active client entry.
void CGameControllerDouDizhu::SnapChatIdentity(int Id, const doudizhu::CVisualIdentity &Identity)
{
	CNetObj_ClientInfo ClientInfo = {};
	StrToInts(ClientInfo.m_aName, std::size(ClientInfo.m_aName), Identity.m_aName);
	StrToInts(ClientInfo.m_aClan, std::size(ClientInfo.m_aClan), Identity.m_aClan);
	ClientInfo.m_Country = Identity.m_Country;
	StrToInts(ClientInfo.m_aSkin, std::size(ClientInfo.m_aSkin), Identity.m_aSkin[0] != '\0' ? Identity.m_aSkin : "default");
	ClientInfo.m_UseCustomColor = Identity.m_UseCustomColor;
	ClientInfo.m_ColorBody = Identity.m_ColorBody;
	ClientInfo.m_ColorFeet = Identity.m_ColorFeet;
	Server()->SnapNewItem(Id, ClientInfo);

	CNetObj_PlayerInfo PlayerInfo = {};
	PlayerInfo.m_Local = 0;
	PlayerInfo.m_ClientId = Id;
	// Any player info marks the client active, which is what the chat name and
	// the tee preview need. TEAM_SPECTATORS keeps the stand-in out of the red
	// team scoreboard, where it is not a player of the table.
	PlayerInfo.m_Team = TEAM_SPECTATORS;
	PlayerInfo.m_Score = 0;
	PlayerInfo.m_Latency = 0;
	Server()->SnapNewItem(Id, PlayerInfo);
}

// Projects the stand-in of the oldest unfinished line of every slot for this
// viewer. The identity is re-sent on every snapshot while the message waits,
// because the client drops a name it no longer receives a player info for.
void CGameControllerDouDizhu::SnapChatHeads(int ViewerClientId, int ServerTick)
{
	if(ViewerClientId < 0 || ViewerClientId >= MAX_CLIENTS)
		return;
	// The resource room borrows the chat slots for its 76 entries, so a stand-in
	// with the same id would overwrite a resource picture. Lines wait instead.
	if(m_aFlow[ViewerClientId] == EClientFlow::RESOURCE)
		return;

	for(int Slot = 0; Slot < doudizhu::CVisualId::CHAT_HEADS; Slot++)
	{
		int Oldest = -1;
		for(int Index = 0; Index < MAX_QUEUED_CHATS; Index++)
		{
			const CQueuedChat &Candidate = m_aQueuedChat[Index];
			if(!Candidate.m_Active || Candidate.m_Slot != Slot)
				continue;
			if(!Candidate.m_aPending[ViewerClientId])
				continue;
			if(Oldest < 0 || Candidate.m_Sequence < m_aQueuedChat[Oldest].m_Sequence)
				Oldest = Index;
		}
		if(Oldest < 0)
			continue;
		const int Id = m_aChatHeadId[ViewerClientId][Slot];
		if(Id < 0)
			continue;
		const CQueuedChat &Message = m_aQueuedChat[Oldest];
		SnapChatIdentity(Id, Message.m_Identity);
		if(m_aChatHeadSequence[ViewerClientId][Slot] != Message.m_Sequence)
		{
			m_aChatHeadSequence[ViewerClientId][Slot] = Message.m_Sequence;
			m_aChatHeadTick[ViewerClientId][Slot] = ServerTick;
		}
	}
}

// Sends every line whose stand-in identity has been on the wire for long enough.
// The threshold is a fixed two ticks rather than a snapshot acknowledgement:
// that keeps the receiver's client info ahead of the message in practice
// without widening the server interface. It is not a strict ordering guarantee
// between an unreliable snapshot and a vital chat message.
void CGameControllerDouDizhu::FlushQueuedChat(int ServerTick)
{
	// A line that no receiver can be served for must not block its slot forever,
	// for example while the only receiver sits in the resource room.
	constexpr int MAX_AGE_TICKS = 15 * 50;

	for(int Index = 0; Index < MAX_QUEUED_CHATS; Index++)
	{
		CQueuedChat &Message = m_aQueuedChat[Index];
		if(!Message.m_Active)
			continue;

		const bool Expired = ServerTick - Message.m_QueuedTick > MAX_AGE_TICKS;
		bool AnyPending = false;
		for(int Client = 0; Client < MAX_CLIENTS; Client++)
		{
			if(!Message.m_aPending[Client])
				continue;
			const bool Dropping = Expired || GameServer()->m_apPlayers[Client] == nullptr ||
				!ReceivesChat(Client, Message.m_Team, Message.m_VersionFlags);
			if(Dropping)
			{
				if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
				{
					const char *pReason = Expired ? "expired" :
						(GameServer()->m_apPlayers[Client] == nullptr ? "left" : "out-of-range");
					log_info("doudizhu-test", "chat dropped; slot=%d seq=%d receiver=%d reason=%s",
						Message.m_Slot, Message.m_Sequence, Client, pReason);
				}
				Message.m_aPending[Client] = false;
				Message.m_aSent[Client] = true;
				continue;
			}
			// The slot may not carry a stand-in for this receiver yet: the
			// resource room borrows it, or the id map has not been rebuilt.
			const int Slot = Message.m_Slot;
			const int Id = m_aChatHeadId[Client][Slot];
			const int IdentityTick = m_aChatHeadTick[Client][Slot];
			if(Id < 0 || IdentityTick < 0 || m_aChatHeadSequence[Client][Slot] != Message.m_Sequence)
			{
				AnyPending = true;
				continue;
			}
			if(ServerTick <= IdentityTick + 2)
			{
				AnyPending = true;
				continue;
			}

			CNetMsg_Sv_Chat Out;
			Out.m_Team = Message.m_Team == TEAM_ALL ? 0 : 1;
			Out.m_ClientId = Id;
			Out.m_pMessage = Message.m_aText;
			Server()->SendPackMsg(&Out, MSGFLAG_VITAL | MSGFLAG_NORECORD, Client);
			if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
			{
				log_info("doudizhu-test", "chat delivered; slot=%d seq=%d proxy_id=%d receiver=%d",
					Message.m_Slot, Message.m_Sequence, Id, Client);
			}
			Message.m_aPending[Client] = false;
			Message.m_aSent[Client] = true;
		}

		if(!AnyPending)
			Message = CQueuedChat{};
	}
}

void CGameControllerDouDizhu::SendStatus(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;

	const int ViewerSeat = m_Session.SeatOfClient(ClientId);
	char aBuffer[256];

	if(ViewerSeat < 0)
	{
		str_format(aBuffer, sizeof(aBuffer), "doudizhu: spectating, state %s", SessionStateName(m_Session.State()));
		GameServer()->SendChatTarget(ClientId, aBuffer);
		return;
	}

	const int ActingSeat = m_Session.ActingSeat();
	const int Remaining = m_Session.DeadlineTicks();
	char aActing[8];
	if(ActingSeat < 0)
		str_copy(aActing, "-", sizeof(aActing));
	else
		str_copy(aActing, RelativeSeatLabel(RelativeSeat(ActingSeat, ViewerSeat, m_Session.SeatCount())), sizeof(aActing));

	const int HandSize = static_cast<int>(m_Session.Seat(ViewerSeat).m_Hand.size());
	const int Visible = std::min(VISIBLE_HAND_CARDS, HandSize);

	str_format(aBuffer, sizeof(aBuffer),
		"doudizhu: %s turn=%s %d.%02ds selected=%d shown=%d/%d",
		SessionStateName(m_Session.State()), aActing,
		Remaining / 50, (Remaining % 50) * 2,
		m_aSelectedCount[ViewerSeat], Visible, HandSize);
	GameServer()->SendChatTarget(ClientId, aBuffer);
}

vec2 CGameControllerDouDizhu::ViewerRelativeTarget(int ClientId) const
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return vec2(0.0f, 0.0f);
	CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId];
	if(pPlayer == nullptr)
		return vec2(0.0f, 0.0f);

	// The local character sits on the anchor of the viewer's own region, so the
	// result has to be a vector relative to that anchor, not an absolute world
	// position. `ConvertTargetToWorld` adds the position it is given, so passing
	// the region origin would fold the region offset into the result: in the
	// resource room that is x=-4096, which the MAX_AIM_DISTANCE clamp then
	// collapses to a direction that has nothing to do with where the cursor is,
	// and every button in that room becomes unclickable. Passing the zero vector
	// keeps the camera transform (zoom, deadzone, follow factor) and drops the
	// region offset, which is exactly the viewer relative frame CLayout uses.
	// Note that CPlayer::CCameraInfo is a public member but its last input is
	// not, so the controller keeps its own copy of the raw input.
	const CNetObj_PlayerInput &Input = m_aLastInput[ClientId];
	vec2 Target = pPlayer->m_CameraInfo.ConvertTargetToWorld(vec2(0.0f, 0.0f), vec2(Input.m_TargetX, Input.m_TargetY));
	const float Length = length(Target);
	if(Length > MAX_AIM_DISTANCE)
		Target = normalize_pre_length(Target, Length) * MAX_AIM_DISTANCE;
	return Target;
}

bool CGameControllerDouDizhu::TrySelectCard(int Seat, const vec2 &ViewerRelativeTarget)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return false;
	const int HandSize = static_cast<int>(m_Session.Seat(Seat).m_Hand.size());
	if(HandSize <= 0)
		return false;

	m_ProjectionInput.m_pSelected = m_aSelected[Seat];
	m_ProjectionInput.m_SelectedCount = m_aSelectedCount[Seat];
	m_ProjectionInput.m_VisibleHandCards = VISIBLE_HAND_CARDS;
	const int Index = HitTestHandCard(m_ProjectionInput, HandSize, ViewerRelativeTarget.x, ViewerRelativeTarget.y);
	if(Index < 0)
		return false;

	return TryToggleCard(Seat, Index);
}

bool CGameControllerDouDizhu::TryToggleCard(int Seat, int Index)
{
	const int HandSize = static_cast<int>(m_Session.Seat(Seat).m_Hand.size());
	if(Index < 0 || Index >= HandSize || Index >= MAX_HAND_CARDS)
		return false;

	m_aSelected[Seat][Index] = !m_aSelected[Seat][Index];
	m_aSelectedCount[Seat] = 0;
	for(int Card = 0; Card < HandSize && Card < MAX_HAND_CARDS; Card++)
	{
		if(m_aSelected[Seat][Card])
			m_aSelectedCount[Seat]++;
	}
	m_ProjectionInput.m_SelectedCount = m_aSelectedCount[Seat];
	return true;
}

void CGameControllerDouDizhu::ReportError(int Seat, const char *pError)
{
	if(pError == nullptr || pError[0] == '\0')
		return;
	const int ClientId = m_Session.ClientInSeat(Seat);
	if(ClientId < 0)
		return;
	char aBuffer[192];
	str_format(aBuffer, sizeof(aBuffer), "doudizhu: %s", pError);
	GameServer()->SendChatTarget(ClientId, aBuffer);
}

// Flow and region helpers. A client's flow is the single source of truth for
// where it is: it decides the region, the anchor of every projection and which
// input path the client gets. The stored flow is only ever written by SetFlow,
// which keeps the region in step, and reconciled by RefreshFlow, which is the
// only place that turns the session state into a flow.
doudizhu::ERegion CGameControllerDouDizhu::RegionForClient(int ClientId) const
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return doudizhu::ERegion::LOBBY;
	switch(m_aFlow[ClientId])
	{
	case EClientFlow::RESOURCE: return doudizhu::ERegion::RESOURCE;
	case EClientFlow::LOBBY: return doudizhu::ERegion::LOBBY;
	case EClientFlow::SPECTATOR:
	case EClientFlow::SEATED:
	default:
		// Both the seated player and the spectator watch the table, which is the
		// only anchor the table projection geometry is written against.
		return doudizhu::ERegion::TABLE;
	}
}

vec2 CGameControllerDouDizhu::ClientOrigin(int ClientId) const
{
	return doudizhu::RegionOrigin(RegionForClient(ClientId));
}

// The flow the facts currently imply. A seat wins over everything, because a
// seated client must never be sent a lobby or room projection while its cards
// are in play. Loading wins over the lobby while the room is enabled, but only
// until the list has settled. The spectator flag is left to the stored value,
// because nothing else can tell a spectator from a lobby visitor.
EClientFlow CGameControllerDouDizhu::FlowForClient(int ClientId) const
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return EClientFlow::LOBBY;
	if(IsSeatedClient(ClientId))
		return EClientFlow::SEATED;
	if(g_Config.m_SvDdzResourceRoom && !m_ResourceRoom.IsReady(ClientId))
		return EClientFlow::RESOURCE;
	if(m_aFlow[ClientId] == EClientFlow::SPECTATOR)
		return EClientFlow::SPECTATOR;
	return EClientFlow::LOBBY;
}

void CGameControllerDouDizhu::SetFlow(int ClientId, EClientFlow Flow)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(m_aFlow[ClientId] == Flow)
		return;
	m_aFlow[ClientId] = Flow;
	m_aRegion[ClientId] = RegionForClient(ClientId);
	log_info("doudizhu", "flow change; client_id=%d flow=%d region=%s", ClientId, static_cast<int>(Flow),
		doudizhu::RegionName(m_aRegion[ClientId]));
}

bool CGameControllerDouDizhu::RefreshFlow(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	const EClientFlow Wanted = FlowForClient(ClientId);
	if(Wanted == m_aFlow[ClientId])
		return false;
	SetFlow(ClientId, Wanted);
	PlaceCharacter(ClientId);
	return true;
}

// Puts the client's character on the anchor of its region. The stock client only
// ever draws the local tee, and it derives the cursor from that tee, so moving
// the character is what selects the room the viewer sees.
void CGameControllerDouDizhu::PlaceCharacter(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId];
	if(pPlayer == nullptr)
		return;
	CCharacter *pCharacter = pPlayer->GetCharacter();
	if(pCharacter == nullptr)
	{
		// Without a character the client cannot aim, so a client that is allowed to
		// be in game is respawned; CanSpawn then reports the right anchor.
		if(pPlayer->GetTeam() != TEAM_SPECTATORS)
			pPlayer->Respawn();
		return;
	}
	const vec2 Origin = ClientOrigin(ClientId);
	if(length(pCharacter->Core()->m_Pos - Origin) > 1.0f)
		pCharacter->SetPosition(Origin);
	pCharacter->SetVelocity(vec2(0.0f, 0.0f));
}

// Copies the display identity of every seat from the fact that currently owns
// it: a real client while it holds the seat, the last known identity of that
// seat after a handoff, and a generated label for a server driven seat.
void CGameControllerDouDizhu::UpdateSeatIdentities()
{
	for(int Seat = 0; Seat < m_Session.SeatCount(); Seat++)
		RefreshSeatIdentity(Seat);
}

void CGameControllerDouDizhu::RefreshSeatIdentity(int Seat)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	doudizhu::CVisualIdentity Identity;
	const int ClientId = m_Session.ClientInSeat(Seat);
	if(ClientId >= 0 && ClientId < MAX_CLIENTS && GameServer()->m_apPlayers[ClientId] != nullptr)
	{
		CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId];
		Identity.m_Valid = true;
		str_copy(Identity.m_aName, Server()->ClientName(ClientId), sizeof(Identity.m_aName));
		str_copy(Identity.m_aClan, Server()->ClientClan(ClientId), sizeof(Identity.m_aClan));
		Identity.m_Country = Server()->ClientCountry(ClientId);
		const CTeeInfo &Tee = pPlayer->TeeInfos();
		str_copy(Identity.m_aSkin, Tee.m_aSkinName[0] != '\0' ? Tee.m_aSkinName : "default", sizeof(Identity.m_aSkin));
		Identity.m_UseCustomColor = Tee.m_UseCustomColor ? 1 : 0;
		Identity.m_ColorBody = Tee.m_ColorBody;
		Identity.m_ColorFeet = Tee.m_ColorFeet;
		m_aSeatIdentity[Seat] = Identity;
		return;
	}
	// A seat nobody holds still shows who played there, which is what a handoff
	// needs: the cards stay visible under a stable name until the hand ends.
	if(m_aSeatIdentity[Seat].m_Valid && (m_aSeatHandoff[Seat] || m_Session.IsBot(Seat)))
		return;
	Identity.m_Valid = true;
	if(m_Session.IsBot(Seat))
	{
		char aName[MAX_NAME_LENGTH];
		str_format(aName, sizeof(aName), "AI %c", 'A' + Seat);
		str_copy(Identity.m_aName, aName, sizeof(Identity.m_aName));
		str_copy(Identity.m_aSkin, "default", sizeof(Identity.m_aSkin));
	}
	else
	{
		// An empty seat reads as a free chair: a neutral skin and no name.
		Identity.m_Valid = false;
		str_copy(Identity.m_aSkin, "default", sizeof(Identity.m_aSkin));
	}
	m_aSeatIdentity[Seat] = Identity;
}

// Releases a seat that a client leaves outside a hand. The seat keeps its number
// and its score, so the table stays readable, but it loses its cards and its
// readiness: the next hand cannot start with a stale ready flag.
void CGameControllerDouDizhu::ReleaseSeatToLobby(int ClientId, int Seat)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	RefreshSeatIdentity(Seat);
	m_Session.ClearSeat(Seat);
	m_Session.SetBot(Seat, false);
	m_aSeatIsBot[Seat] = false;
	m_aSeatHandoff[Seat] = false;
	m_aBotChoice[Seat] = -1;
	m_aLookTargetSeat[Seat] = -1;
	ClearSelection(Seat);
	if(ClientId >= 0 && ClientId < MAX_CLIENTS)
	{
		EndDrag(ClientId);
		m_aFireHeld[ClientId] = false;
		m_aLastInput[ClientId] = {};
		Teams().SetForceCharacterTeam(ClientId, TEAM_FLOCK);
	}
	log_info("doudizhu", "seat released; seat=%d client_id=%d", Seat, ClientId);
}

// Takes a client out of a seat. During a hand the server finishes the hand on
// that seat, because moving the cards of three players to two would change who
// holds what. The seat therefore becomes a server driven seat, keeps its hand,
// its seat number, its play count and the running turn clock, and is marked as a
// handoff so it keeps being driven even with `sv_ddz_bots` off.
//
// The caller has to make sure the client is either still connected or already
// gone: only the session and the seat identity are touched for the player itself,
// never its character, so a disconnect cannot move a destroyed object.
void CGameControllerDouDizhu::HandOffSeat(int ClientId, int Seat)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	// The identity is captured while the client is still there, so the avatar of
	// the seat keeps a readable name for the rest of the hand.
	RefreshSeatIdentity(Seat);
	if(m_Session.State() == ESessionState::LOBBY)
	{
		ReleaseSeatToLobby(ClientId, Seat);
		return;
	}
	m_Session.SetBot(Seat, true);
	m_aSeatIsBot[Seat] = true;
	m_aSeatHandoff[Seat] = true;
	m_aBotChoice[Seat] = -1;
	// The seat was played by a human until now, so it never had a level. It gets
	// one here, from the same config a bot seat would read, and keeps it for the
	// rest of the hand. Reaching this point means a hand is running, because a
	// lobby seat takes the ReleaseSeatToLobby path above.
	m_aBotLevel[Seat] = ResolveBotLevel(Seat);
	log_info("doudizhu", "bot handoff; seat=%d client_id=%d level=%s", Seat, ClientId, doudizhu::BotLevelName(m_aBotLevel[Seat]));
	m_aLookTargetSeat[Seat] = -1;
	ClearSelection(Seat);
	// The seat is a new turn owner, so a think window of the previous owner and a
	// rejected action retry both belong to a seat that no longer exists.
	m_BotThink.Reset();
	m_BotRetryTick = -1;
	if(ClientId >= 0 && ClientId < MAX_CLIENTS)
	{
		EndDrag(ClientId);
		m_aFireHeld[ClientId] = false;
		m_aLastInput[ClientId] = {};
		Teams().SetForceCharacterTeam(ClientId, TEAM_FLOCK);
	}
	log_info("doudizhu", "seat handoff; seat=%d client_id=%d state=%s hand=%d", Seat, ClientId,
		SessionStateName(m_Session.State()), static_cast<int>(m_Session.Seat(Seat).m_Hand.size()));
}

void CGameControllerDouDizhu::MoveClientToLobby(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	m_aSpectateReturn[ClientId] = doudizhu::ERegion::LOBBY;
	SetFlow(ClientId, EClientFlow::LOBBY);
	PlaceCharacter(ClientId);
}

void CGameControllerDouDizhu::EnterSpectator(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(IsSeatedClient(ClientId))
		return;
	// The spectator watches the table but holds no seat, so it is anchored at the
	// table while the projection hides every hand.
	m_aSpectateReturn[ClientId] = doudizhu::ERegion::LOBBY;
	SetFlow(ClientId, EClientFlow::SPECTATOR);
	PlaceCharacter(ClientId);
	GameServer()->SendChatTarget(ClientId, "doudizhu: spectating. Click LEAVE to return to the lobby.");
	log_info("doudizhu", "spectator enter; client_id=%d state=%s", ClientId, SessionStateName(m_Session.State()));
}

void CGameControllerDouDizhu::StartResourceLoading(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(IsSeatedClient(ClientId))
		return;
	if(!m_ResourceRoom.StartLoading(ClientId, Server()->Tick()))
		return;
	GameServer()->SendChatTarget(ClientId, "doudizhu: loading table resources, the list fills up one entry at a time.");
	log_info("doudizhu", "resource load start; client_id=%d", ClientId);
}

// True when the table is still in its lobby and a seat is free, which is exactly
// the condition a client is allowed to take a seat under. A hand in progress must
// not be joinable: taking a seat mid hand would move cards between players.
//
// A drive seat that only the default fill created (no explicit choice by a
// player, no handoff) does not block the join: it exists to let one human play
// alone, so a second human takes it over. A seat that was explicitly switched to
// AI is kept free of joins, so the switch has the effect the player asked for.
bool CGameControllerDouDizhu::CanJoinTable() const
{
	if(m_Session.State() != ESessionState::LOBBY)
		return false;
	for(int Seat = 0; Seat < m_Session.SeatCount(); Seat++)
	{
		if(m_Session.ClientInSeat(Seat) >= 0)
			continue;
		if(!m_Session.IsBot(Seat))
			return true;
		if(m_aSeatHandoff[Seat])
			continue;
		return true;
	}
	return false;
}

void CGameControllerDouDizhu::ToggleSeatBot(int ViewerSeat, int TargetSeat)
{
	if(m_Session.State() != ESessionState::LOBBY)
		return;
	if(TargetSeat < 0 || TargetSeat >= m_Session.SeatCount())
		return;
	if(ViewerSeat >= 0 && TargetSeat == ViewerSeat)
		return;
	// A seat a client holds belongs to that client. Taking it over would move the
	// cards of a player who is still sitting there.
	if(m_Session.ClientInSeat(TargetSeat) >= 0)
		return;
	// A handed off seat belongs to a hand that is still running, so the lobby
	// switch does not exist for it either.
	if(m_aSeatHandoff[TargetSeat])
		return;

	const bool EnableBot = !m_Session.IsBot(TargetSeat);
	m_Session.SetBot(TargetSeat, EnableBot);
	m_aSeatIsBot[TargetSeat] = EnableBot;
	m_aBotChoice[TargetSeat] = EnableBot ? 1 : 0;
	// The level is pinned when the seat becomes a bot, so a config change cannot
	// switch the search under a running hand.
	if(EnableBot)
		m_aBotLevel[TargetSeat] = ResolveBotLevel(TargetSeat);
	m_aLookTargetSeat[TargetSeat] = -1;
	ClearSelection(TargetSeat);
	// The switched seat is a new turn owner, so any pending think window of the
	// previous owner is void.
	m_BotThink.Reset();
	m_BotRetryTick = -1;
	RefreshSeatIdentity(TargetSeat);
	log_info("doudizhu", "bot toggle; seat=%d bot=%d level=%s client_id=%d state=%s", TargetSeat, EnableBot ? 1 : 0,
		doudizhu::BotLevelName(m_aBotLevel[TargetSeat]), ViewerSeat >= 0 ? m_Session.ClientInSeat(ViewerSeat) : -1,
		SessionStateName(m_Session.State()));
}

bool CGameControllerDouDizhu::TryPressButton(int Seat, const vec2 &ViewerRelativeTarget)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return false;
	UpdateProjectionInput(Seat);
	const int Button = HitTestButton(m_ProjectionInput, ViewerRelativeTarget.x, ViewerRelativeTarget.y);
	if(Button < 0)
		return false;

	// The label decides the action, so the same slot can carry a different
	// meaning in each phase without moving the hit target.
	const char *pLabel = m_ProjectionInput.m_apButtonNames[Button];
	if(pLabel == nullptr)
		return false;

	char aError[128] = "";
	bool Applied = false;

	if(str_comp(pLabel, "Ready") == 0)
		Applied = m_Session.Ready(Seat, aError, sizeof(aError));
	else if(str_comp(pLabel, "Bid1") == 0)
		Applied = m_Session.Bid(Seat, 1, aError, sizeof(aError));
	else if(str_comp(pLabel, "Bid2") == 0)
		Applied = m_Session.Bid(Seat, 2, aError, sizeof(aError));
	else if(str_comp(pLabel, "Bid3") == 0)
		Applied = m_Session.Bid(Seat, 3, aError, sizeof(aError));
	else if(str_comp(pLabel, "NoBid") == 0)
		Applied = m_Session.Bid(Seat, 0, aError, sizeof(aError));
	else if(str_comp(pLabel, "Rob") == 0)
		Applied = m_Session.Rob(Seat, aError, sizeof(aError));
	else if(str_comp(pLabel, "NoRob") == 0)
		Applied = m_Session.DeclineRob(Seat, aError, sizeof(aError));
	else if(str_comp(pLabel, "Show") == 0)
		Applied = m_Session.Reveal(Seat, aError, sizeof(aError));
	else if(str_comp(pLabel, "NoShow") == 0)
		Applied = m_Session.DeclineReveal(aError, sizeof(aError));
	else if(str_comp(pLabel, "Double") == 0)
		Applied = m_Session.Double(Seat, aError, sizeof(aError));
	else if(str_comp(pLabel, "Play") == 0)
	{
		CCardList Cards;
		const CCardList &Hand = m_Session.Seat(Seat).m_Hand;
		for(int Index = 0; Index < static_cast<int>(Hand.size()) && Index < MAX_HAND_CARDS; Index++)
		{
			if(m_aSelected[Seat][Index])
				Cards.push_back(Hand[Index]);
		}
		if(Cards.empty())
			str_copy(aError, "no cards selected", sizeof(aError));
		else
			Applied = m_Session.Play(Seat, Cards, aError, sizeof(aError));
	}
	else if(str_comp(pLabel, "Pass") == 0)
		Applied = m_Session.Pass(Seat, aError, sizeof(aError));
	else
		return false;

	if(!Applied)
	{
		ReportError(Seat, aError);
		return true;
	}

	// Only a successful play consumes the selection. Doubling, bidding or
	// declining must not clear it: a farmer that doubles still wants to play the
	// cards it already picked.
	if(str_comp(pLabel, "Play") == 0)
		ClearSelection(Seat);
	return true;
}

void CGameControllerDouDizhu::ApplyInputAction(int Seat, bool Confirm)
{
	if(Seat < 0 || Seat >= MAX_SEATS || !Confirm)
		return;

	// The jump key means "commit the current selection": it presses the play
	// button when cards are selected and the pass button otherwise. Both are
	// routed through the button path so the action dispatch and the error
	// reporting exist in exactly one place.
	UpdateProjectionInput(Seat);

	// Pass is only meaningful when the round is open for a follow-up play. When
	// the seat leads a new round it must play, so an empty selection is an error
	// instead of a silent automatic pass.
	const bool PassAvailable = m_Session.State() == ESessionState::PLAYING && !m_Session.IsRoundOpen();
	const char *pWanted = m_aSelectedCount[Seat] > 0 ? "Play" : (PassAvailable ? "Pass" : nullptr);
	if(pWanted != nullptr)
	{
		for(int Button = 0; Button < NUM_BUTTON_SLOTS; Button++)
		{
			if(!m_ProjectionInput.m_aButtons[Button] || m_ProjectionInput.m_apButtonNames[Button] == nullptr)
				continue;
			if(str_comp(m_ProjectionInput.m_apButtonNames[Button], pWanted) != 0)
				continue;
			float OffsetX = 0.0f, OffsetY = 0.0f;
			CLayout::ButtonOffset(Button, &OffsetX, &OffsetY);
			TryPressButton(Seat, vec2(OffsetX, OffsetY));
			return;
		}
	}

	// No matching button in this phase: fall back to the single unambiguous
	// action of the phase, if the phase has one. PLAYING deliberately has no
	// fallback, so a stray confirm cannot give away the turn.
	char aError[128] = "";
	bool Applied = false;
	switch(m_Session.State())
	{
	case ESessionState::LOBBY:
		Applied = m_Session.Ready(Seat, aError, sizeof(aError));
		break;
	case ESessionState::BIDDING:
		Applied = m_Session.Bid(Seat, std::min(3, m_Session.HighestBid() + 1), aError, sizeof(aError));
		break;
	case ESessionState::ROBBING:
		Applied = m_Session.DeclineRob(Seat, aError, sizeof(aError));
		break;
	case ESessionState::REVEAL:
		Applied = m_Session.DeclineReveal(aError, sizeof(aError));
		break;
	case ESessionState::PLAYING:
		ReportError(Seat, m_aSelectedCount[Seat] > 0 ? "selected cards cannot be played" : "no cards selected");
		return;
	default:
		break;
	}
	if(!Applied)
		ReportError(Seat, aError);
}

void CGameControllerDouDizhu::UpdateLookTarget(int Seat, const vec2 &ViewerRelativeTarget)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	// Looking down means looking at the own hand, which is the neutral pose.
	// Horizontal aiming selects the opponent on that side. The choice is made
	// in viewer relative space, so it is identical on every client.
	if(std::fabs(ViewerRelativeTarget.x) <= std::fabs(ViewerRelativeTarget.y) * 0.5f)
	{
		m_aLookTargetSeat[Seat] = -1;
		return;
	}
	const int Offset = ViewerRelativeTarget.x > 0.0f ? 1 : 2;
	m_aLookTargetSeat[Seat] = (Seat + Offset) % m_Session.SeatCount();
}

bool CGameControllerDouDizhu::HandleDirectInput(int ClientId, CNetObj_PlayerInput *pInput)
{
	if(pInput == nullptr)
		return false;
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	// A client without a seat is in the lobby, in the resource room or in the
	// spectator view. The same raw input path serves all three, so a click is a
	// click for every view and there is only one place that decides what a press
	// means.
	if(!IsSeatedClient(ClientId))
		return HandleLobbyInput(ClientId, pInput);

	const int Seat = m_Session.SeatOfClient(ClientId);
	if(Seat < 0)
		return false;

	// Menu, chat and scoreboard keep the stock meaning: the cursor belongs to
	// the interface, so the table must not act on it. Movement is still
	// neutralised so the character cannot drift.
	if(HasUiFocus(pInput->m_PlayerFlags))
	{
		EndDrag(ClientId);
		m_aFireHeld[ClientId] = false;
		ClearMovementInput(pInput);
		m_aLastInput[ClientId] = *pInput;
		return true;
	}

	const CNetObj_PlayerInput Previous = m_aLastInput[ClientId];
	const bool FirePressed = CountInput(Previous.m_Fire, pInput->m_Fire).m_Presses > 0;
	const bool JumpPressed = CountInput(Previous.m_Jump, pInput->m_Jump).m_Presses > 0;
	// The client keeps the low bit of m_Fire set while the button is held and
	// increments the counter every frame, so the low bit is the held state and a
	// change of the counter is the press edge.
	const bool FireDown = (pInput->m_Fire & 1) != 0;

	// Cache the raw input before it is neutralised: the aim target is read from
	// here, because the player object does not expose its last raw input.
	m_aLastInput[ClientId] = *pInput;

	const vec2 ViewerTarget = ViewerRelativeTarget(ClientId);
	UpdateLookTarget(Seat, ViewerTarget);

	if(FirePressed)
	{
		// The lobby AI switch sits above an empty opponent seat and is a click of
		// its own: it is checked before the phase buttons and before the hand, so
		// a press near an opponent never selects a card instead.
		UpdateProjectionInput(Seat);
		const int ToggledSeat = HitTestSeatToggle(m_ProjectionInput, Seat, m_Session.SeatCount(), ViewerTarget.x, ViewerTarget.y);
		if(ToggledSeat >= 0)
		{
			ToggleSeatBot(Seat, ToggledSeat);
			EndDrag(ClientId);
		}
		// Buttons win over cards: they are smaller and closer, so a hit there is
		// unambiguous. A press that lands on a button never starts a drag, so the
		// cursor passing over the hand afterwards cannot select anything.
		else if(TryPressButton(Seat, ViewerTarget))
		{
			EndDrag(ClientId);
		}
		else
		{
			EndDrag(ClientId);
			m_aDragging[ClientId] = true;
			const int HandSize = static_cast<int>(m_Session.Seat(Seat).m_Hand.size());
			m_ProjectionInput.m_pSelected = m_aSelected[Seat];
			m_ProjectionInput.m_VisibleHandCards = VISIBLE_HAND_CARDS;
			const int Index = HitTestHandCard(m_ProjectionInput, HandSize, ViewerTarget.x, ViewerTarget.y);
			if(Index >= 0)
			{
				TryToggleCard(Seat, Index);
				m_aDragVisited[ClientId][Index] = true;
			}
		}
	}
	else if(FireDown && m_aDragging[ClientId])
	{
		// A drag toggles each card exactly once, so moving back over a card does
		// not undo the selection made when the cursor first crossed it.
		const int HandSize = static_cast<int>(m_Session.Seat(Seat).m_Hand.size());
		m_ProjectionInput.m_pSelected = m_aSelected[Seat];
		m_ProjectionInput.m_VisibleHandCards = VISIBLE_HAND_CARDS;
		const int Index = HitTestHandCard(m_ProjectionInput, HandSize, ViewerTarget.x, ViewerTarget.y);
		if(Index >= 0 && !m_aDragVisited[ClientId][Index])
		{
			TryToggleCard(Seat, Index);
			m_aDragVisited[ClientId][Index] = true;
		}
	}

	if(!FireDown && m_aFireHeld[ClientId])
		EndDrag(ClientId);
	m_aFireHeld[ClientId] = FireDown;

	if(JumpPressed)
		ApplyInputAction(Seat, true);

	ClearMovementInput(pInput);
	return true;
}

void CGameControllerDouDizhu::Snap(int SnappingClient)
{
	IGameController::Snap(SnappingClient);

	if(SnappingClient >= 0 && Server()->IsSixup(SnappingClient))
		return;

	// A projected table uses more client ids than an old client accepts. Such a
	// client was already moved to the spectators on connect; this check also
	// covers a client that reconnects with an older build, and it must run before
	// any projected object is snapped because a stock client would read the ids
	// past its own limit as other players.
	if(SnappingClient >= 0 && !Server()->ClientSupportsServerMaxClients(SnappingClient))
		return;

	const int ViewerSeat = SnappingClient < 0 ? -1 : m_Session.SeatOfClient(SnappingClient);
	const int ServerTick = Server()->Tick();
	// Order matters: the slot map and the freeze windows are inputs of the
	// projection, and the projection input copies both.
	UpdateVisualIds(SnappingClient);
	UpdateFreezeWindows(ServerTick);
	// The projection input is built for one client, and which view a client gets
	// depends on the flow stored for it, so the id is set before the input is
	// filled and cleared again after the snapshot is written.
	m_ProjectionClientId = SnappingClient;

	// The view is decided here, once, and every builder below writes relative
	// geometry: SnapProjection adds the anchor of the chosen region.
	EClientFlow Flow = EClientFlow::LOBBY;
	if(SnappingClient < 0)
		Flow = EClientFlow::SPECTATOR;
	else
		Flow = m_aFlow[SnappingClient];
	m_ProjectionRegion = doudizhu::ERegion::LOBBY;

	CProjection Projection;
	switch(Flow)
	{
	case EClientFlow::RESOURCE:
		m_ProjectionRegion = doudizhu::ERegion::RESOURCE;
		UpdateLobbyProjectionInput(ViewerSeat, SnappingClient);
		m_ProjectionInput.m_ViewerClientId = SnappingClient;
		Projection = BuildResourceProjection(m_ProjectionInput);
		break;
	case EClientFlow::LOBBY:
		m_ProjectionRegion = doudizhu::ERegion::LOBBY;
		UpdateLobbyProjectionInput(ViewerSeat, SnappingClient);
		m_ProjectionInput.m_ViewerClientId = SnappingClient;
		UpdateSeatIdentities();
		Projection = BuildLobbyProjection(m_ProjectionInput);
		break;
	case EClientFlow::SPECTATOR:
		m_ProjectionRegion = doudizhu::ERegion::TABLE;
		UpdateSpectatorProjectionInput(SnappingClient);
		m_ProjectionInput.m_ViewerClientId = SnappingClient;
		Projection = BuildProjection(m_Session, -1, m_ProjectionInput);
		break;
	case EClientFlow::SEATED:
	default:
		m_ProjectionRegion = doudizhu::ERegion::TABLE;
		UpdateProjectionInput(ViewerSeat);
		m_ProjectionInput.m_ViewerClientId = SnappingClient;
		Projection = BuildProjection(m_Session, ViewerSeat, m_ProjectionInput);
		break;
	}

	SnapProjection(SnappingClient, Projection);

	// Chat stand-ins are snapped in the same tick as the rest of the view, so a
	// queued line can be delivered once the receiver has had the identity.
	if(SnappingClient >= 0)
		SnapChatHeads(SnappingClient, ServerTick);

	if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
		DumpProjectionForTest(SnappingClient, Projection);

	m_ProjectionClientId = -1;
}

void CGameControllerDouDizhu::SnapProjection(int SnappingClient, const CProjection &Projection)
{
	const vec2 Origin = doudizhu::RegionOrigin(m_ProjectionRegion);
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		// The viewer's own avatar is already sent by the stock player and
		// character snapshot, with the local client id the client needs for the
		// mouse angle. Sending it twice would put two objects with the same id
		// into one snapshot. The id check keeps a spectator's version of seat 0:
		// a spectator has no real avatar of its own.
		if(Tee.m_Role == EVisualRole::AVATAR && Tee.m_RelativeSeat == 0 && Tee.m_Id == SnappingClient)
			continue;

		// Only an object that stands for a person carries its name; a card, a
		// button and a resource entry keep theirs empty so no name plate covers
		// them. The hint is the one readable text besides the names.
		CNetObj_ClientInfo ClientInfo = {};
		StrToInts(ClientInfo.m_aName, std::size(ClientInfo.m_aName), RoleShowsName(Tee.m_Role) ? Tee.m_aName : "");
		StrToInts(ClientInfo.m_aClan, std::size(ClientInfo.m_aClan), RoleShowsName(Tee.m_Role) ? Tee.m_aClan : "");
		ClientInfo.m_Country = RoleShowsName(Tee.m_Role) ? Tee.m_Country : -1;
		StrToInts(ClientInfo.m_aSkin, std::size(ClientInfo.m_aSkin), Tee.m_aSkin[0] != '\0' ? Tee.m_aSkin : "default");
		ClientInfo.m_UseCustomColor = Tee.m_UseCustomColor;
		ClientInfo.m_ColorBody = Tee.m_ColorBody;
		ClientInfo.m_ColorFeet = Tee.m_ColorFeet;
		Server()->SnapNewItem(Tee.m_Id, ClientInfo);

		CNetObj_PlayerInfo PlayerInfo = {};
		PlayerInfo.m_Local = 0;
		PlayerInfo.m_ClientId = Tee.m_Id;
		// Avatars use the red team so they appear in the player section of the
		// scoreboard; cards and buttons use blue so they do not.
		PlayerInfo.m_Team = Tee.m_Role == EVisualRole::AVATAR || Tee.m_Role == EVisualRole::LOBBY_AVATAR ? TEAM_RED : TEAM_BLUE;
		PlayerInfo.m_Score = Tee.m_Score;
		PlayerInfo.m_Latency = 0;
		Server()->SnapNewItem(Tee.m_Id, PlayerInfo);

		CNetObj_Character Character = {};
		Character.m_Tick = Server()->Tick();
		Character.m_X = round_to_int(Tee.m_X + Origin.x);
		Character.m_Y = round_to_int(Tee.m_Y + Origin.y);
		Character.m_VelX = 0;
		Character.m_VelY = 0;
		Character.m_Angle = round_to_int(angle(vec2(Tee.m_TargetX, Tee.m_TargetY)) * 256.0f);
		Character.m_Direction = 0;
		Character.m_Jumped = 0;
		Character.m_HookedPlayer = -1;
		Character.m_HookState = 0;
		Character.m_HookTick = 0;
		Character.m_HookX = round_to_int(Tee.m_X + Origin.x);
		Character.m_HookY = round_to_int(Tee.m_Y + Origin.y);
		Character.m_HookDx = 0;
		Character.m_HookDy = 0;
		Character.m_PlayerFlags = 0;
		Character.m_Health = 10;
		Character.m_Armor = 0;
		Character.m_AmmoCount = -1;
		// A negative weapon makes the client skip the weapon sprite entirely, which
		// is what keeps a hammer off a card face.
		Character.m_Weapon = -1;
		Character.m_Emote = EMOTE_NORMAL;
		Character.m_AttackTick = 0;
		Server()->SnapNewItem(Tee.m_Id, Character);

		CNetObj_DDNetCharacter DDNetCharacter = {};
		// All flags stay zero. CHARACTERFLAG_SOLO would render the tee
		// translucent and CHARACTERFLAG_MOVEMENTS_DISABLED would render it
		// frozen; either would make the card face unreadable.
		DDNetCharacter.m_Flags = 0;
		// A freeze window is the countdown bar. Zero means no bar, and -1 would
		// mean deep frozen.
		DDNetCharacter.m_FreezeEnd = Tee.m_FreezeEnd;
		DDNetCharacter.m_Jumps = 2;
		DDNetCharacter.m_TeleCheckpoint = -1;
		DDNetCharacter.m_StrongWeakId = Tee.m_Id;
		// m_JumpedTotal != -1 is what makes the client take the eye direction
		// from m_TargetX/Y instead of the legacy angle field.
		DDNetCharacter.m_JumpedTotal = 0;
		DDNetCharacter.m_NinjaActivationTick = -1;
		DDNetCharacter.m_FreezeStart = Tee.m_FreezeStart;
		DDNetCharacter.m_TargetX = round_to_int(Tee.m_TargetX * AIM_QUANTIZATION);
		DDNetCharacter.m_TargetY = round_to_int(Tee.m_TargetY * AIM_QUANTIZATION);
		DDNetCharacter.m_TuneZoneOverride = TuneZone::OVERRIDE_NONE;
		Server()->SnapNewItem(Tee.m_Id, DDNetCharacter);
	}
}

// Writes the values the snapshot actually carries for one viewer. This exists
// because client pixels cannot be read on the acceptance desktop: the client
// screenshot path returns at the `WindowActive()` gate
// (src/engine/client/graphics_threaded.cpp:706) and reads no pixels. Everything
// written here is copied from the assignments above, so the table is the
// snapshot rather than a second opinion about it.
void CGameControllerDouDizhu::DumpProjectionForTest(int SnappingClient, const doudizhu::CProjection &Projection)
{
	const int Tick = Server()->Tick();
	const int Slot = SnappingClient + 1;
	if(Slot < 0 || Slot > MAX_CLIENTS)
		return;
	if(m_aTestProjectionLastTick[Slot] >= 0 && Tick - m_aTestProjectionLastTick[Slot] < 25)
		return;
	m_aTestProjectionLastTick[Slot] = Tick;

	const int ViewerSeat = Projection.m_ViewerSeat;
	char aName[64];
	if(SnappingClient < 0)
	{
		str_copy(aName, "projection-spectator", sizeof(aName));
	}
	else
	{
		// The dump is named by the view, not by the seat: a client in the resource
		// room or the lobby has no seat but still needs its own file.
		switch(m_aFlow[SnappingClient])
		{
		case EClientFlow::RESOURCE:
			str_format(aName, sizeof(aName), "projection-resource-client%d", SnappingClient);
			break;
		case EClientFlow::LOBBY:
			str_format(aName, sizeof(aName), "projection-lobby-client%d", SnappingClient);
			break;
		case EClientFlow::SPECTATOR:
			str_format(aName, sizeof(aName), "projection-spectator-client%d", SnappingClient);
			break;
		case EClientFlow::SEATED:
		default:
			str_format(aName, sizeof(aName), "projection-viewer%d-client%d", ViewerSeat, SnappingClient);
			break;
		}
	}

	WriteProjectionFile(aName, Tick, Projection);

	// Item 6 has to tell the lifted state apart from the post confirm state, so
	// every input frame also keeps a numbered snapshot. Only the most recent
	// ones are worth keeping; the count stops the directory from growing without
	// bound while a long hand is played.
	if(Config()->m_SvDdzTestInput && m_TestProjectionHistoryCount < MAX_TEST_PROJECTION_HISTORY)
	{
		char aHistory[96];
		str_format(aHistory, sizeof(aHistory), "%s-t%d-step%d", aName, Tick, m_TestInputStep);
		WriteProjectionFile(aHistory, Tick, Projection);
		m_TestProjectionHistoryCount++;
	}
}

void CGameControllerDouDizhu::WriteProjectionFile(const char *pBaseName, int Tick, const doudizhu::CProjection &Projection)
{
	const int ViewerSeat = Projection.m_ViewerSeat;
	// Every projected coordinate is viewer relative, so the file carries the
	// world coordinate the snapshot actually sends: the anchor of the region the
	// viewer is in plus the offset.
	const vec2 Origin = doudizhu::RegionOrigin(m_ProjectionRegion);
	char aName[96];
	str_format(aName, sizeof(aName), "%s.csv", pBaseName);

	char aPath[IO_MAX_PATH_LENGTH];
	str_format(aPath, sizeof(aPath), "%s/%s", Config()->m_SvDdzTestProjectionDir, aName);

	char aWholePath[IO_MAX_PATH_LENGTH];
	IOHANDLE File = GameServer()->Storage()->OpenFile(aPath, IOFLAG_WRITE, IStorage::TYPE_ABSOLUTE, aWholePath, sizeof(aWholePath));
	if(!File)
	{
		log_error("doudizhu-test", "cannot open projection dump '%s'", aPath);
		return;
	}

	char aBuffer[1024];
	str_format(aBuffer, sizeof(aBuffer),
		"tick,role,slot,id,seat,relativeSeat,cardIndex,x,y,targetX,targetY,angle,name,skin,weapon,flags,freezeStart,freezeEnd,jumpedTotal,team,score\n");
	io_write(File, aBuffer, str_length(aBuffer));

	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		// The viewer's own avatar is skipped in the snapshot loop above; the
		// client renders its own tee from the stock player and character
		// snapshot instead. It is written here so the table stays complete, and
		// it carries the values the stock path produces: the character is pinned
		// to the anchor of its region by Tick() and the eye direction comes from
		// the same `LookDirection` call the projection uses. Its weapon is -1
		// because the modifier hides it, and its name and skin come from the seat
		// identity, which is what the stock client info of that player carries.
		if(Tee.m_Role == EVisualRole::AVATAR && Tee.m_RelativeSeat == 0)
		{
			float TargetX = 0.0f, TargetY = 1.0f;
			const int LookSeat = m_aLookTargetSeat[Tee.m_Seat];
			if(LookSeat >= 0)
				LookDirection(0, RelativeSeat(LookSeat, ViewerSeat, m_Session.SeatCount()), &TargetX, &TargetY);
			str_format(aBuffer, sizeof(aBuffer),
				"%d,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%s,%s,%d,%d,%d,%d,%d,%d,%d\n",
				Tick, VisualRoleName(Tee.m_Role), Tee.m_Slot, Tee.m_Id, Tee.m_Seat, Tee.m_RelativeSeat, Tee.m_CardIndex,
				round_to_int(Origin.x + Tee.m_X), round_to_int(Origin.y + Tee.m_Y),
				round_to_int(TargetX * AIM_QUANTIZATION), round_to_int(TargetY * AIM_QUANTIZATION),
				round_to_int(angle(vec2(TargetX, TargetY)) * 256.0f),
				Tee.m_aName, Tee.m_aSkin[0] != '\0' ? Tee.m_aSkin : "default", -1,
				0, m_aFreezeStart[Tee.m_Seat], m_aFreezeEnd[Tee.m_Seat], 0, TEAM_RED, Tee.m_Score);
			io_write(File, aBuffer, str_length(aBuffer));
			continue;
		}

		str_format(aBuffer, sizeof(aBuffer),
			"%d,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%s,%s,%d,%d,%d,%d,%d,%d,%d\n",
			Tick, VisualRoleName(Tee.m_Role), Tee.m_Slot, Tee.m_Id, Tee.m_Seat, Tee.m_RelativeSeat, Tee.m_CardIndex,
			round_to_int(Origin.x + Tee.m_X), round_to_int(Origin.y + Tee.m_Y),
			round_to_int(Tee.m_TargetX * AIM_QUANTIZATION), round_to_int(Tee.m_TargetY * AIM_QUANTIZATION),
			round_to_int(angle(vec2(Tee.m_TargetX, Tee.m_TargetY)) * 256.0f),
			RoleShowsName(Tee.m_Role) ? Tee.m_aName : "",
			Tee.m_aSkin[0] != '\0' ? Tee.m_aSkin : "default",
			-1, 0, Tee.m_FreezeStart, Tee.m_FreezeEnd, 0,
			Tee.m_Role == EVisualRole::CHAT_HEAD ? TEAM_SPECTATORS : (Tee.m_Role == EVisualRole::AVATAR || Tee.m_Role == EVisualRole::LOBBY_AVATAR ? TEAM_RED : TEAM_BLUE),
			Tee.m_Score);
		io_write(File, aBuffer, str_length(aBuffer));
	}

	io_close(File);
}
