#include "doudizhu.h"

#include <game/gamecore.h>
#include <game/server/doudizhu/bot_nn.h>
#include <game/server/doudizhu/hint.h>
#include <game/server/doudizhu/input.h>
#include <game/server/doudizhu/interaction.h>
#include <game/server/doudizhu/item_projectile.h>
#include <game/server/doudizhu/ready.h>
#include <game/server/doudizhu/readyheart_entity.h>
#include <game/server/doudizhu/resources.h>
#include <game/server/doudizhu/rules.h>
#include <game/server/doudizhu/version.h>
#include <game/server/entities/character.h>
#include <game/server/gamecontext.h>
#include <game/server/player.h>

#include <base/io.h>
#include <base/log.h>
#include <base/secure.h>
#include <base/str.h>
#include <base/vmath.h>

#include <engine/message.h>
#include <engine/server/server.h>
#include <engine/shared/config.h>
#include <engine/shared/protocol.h>
#include <engine/storage.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

using namespace doudizhu;

namespace
{
// Avatar client ids for the two opponents are not fixed: every projected object
// takes an unused client id, see UpdateVisualIds. Ids 0..127 are all reachable
// for a current client, but an old client only accepts 16 or 64 of them, so the
// mapping is built per viewer instead of from a compile time constant.

// Largest aiming distance the client can reach for regular table objects is 360
// with the default cl_mouse_max_distance. The outer spectator arc sits at 485
// to 499 from the origin, so zoomed-out or dyncam clients need a larger clamp
// to hover and click outer-arc spectators; regular table objects stay inside
// 360 and are unaffected.
constexpr float MAX_AIM_DISTANCE = 1024.0f;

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

// How long the acceptance driver leaves a client alone after it arrives in the
// lobby. The real client walks in that window, so the run can show that a moved
// tee still hits the JOIN button. 50 ticks is one second, far longer than any
// input the driver needs and short enough not to slow a hand down.
constexpr int LOBBY_ENTRY_WAIT_TICKS = 50;

void ClearMovementInput(CNetObj_PlayerInput *pInput)
{
	// Keep m_TargetX and m_TargetY: they are the cursor, not movement.
	// The split lives in doudizhu/input.h, where the gtest can reach it: the two
	// walkable rooms keep movement and jump for DDNet's own physics, while the
	// table and the spectator view are fixed compositions.
	NeutralizeFixedViewInput(pInput);
}

// True for the two flows whose character is a real, walking tee. Both rooms have
// a floor in the map and a projection anchored to the region rather than to the
// tee, so the tee can move without moving the room.
//
// The verification room is deliberately absent: it is a fixed composition like
// the table, so its character is pinned every tick and loses movement and jump.
bool FlowAllowsMovement(EClientFlow Flow)
{
	return Flow == EClientFlow::RESOURCE || Flow == EClientFlow::LOBBY;
}

bool HasUiFocus(int PlayerFlags)
{
	return (PlayerFlags & (PLAYERFLAG_IN_MENU | PLAYERFLAG_CHATTING | PLAYERFLAG_SCOREBOARD)) != 0;
}

bool ItemWheelSeatOccupied(const doudizhu::CTableSession &Session, int Seat)
{
	if(Seat < 0 || Seat >= Session.SeatCount())
		return false;
	const doudizhu::CSeatState &State = Session.Seat(Seat);
	return State.m_Bot ? State.m_Connected : (State.m_ClientId >= 0 && State.m_Connected);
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

// The state names the status line shows to a Chinese reader. The log and every
// rule facing string keep `SessionStateName`, so a log line is the same whatever
// language the player reads.
const char *SessionStateNameZh(doudizhu::ESessionState State)
{
	switch(State)
	{
	case doudizhu::ESessionState::LOBBY: return "大厅";
	case doudizhu::ESessionState::DEALING: return "发牌";
	case doudizhu::ESessionState::BIDDING: return "叫分";
	case doudizhu::ESessionState::ROBBING: return "抢地主";
	case doudizhu::ESessionState::BOTTOM_REVEAL: return "亮底牌";
	case doudizhu::ESessionState::REVEAL: return "明牌";
	case doudizhu::ESessionState::PLAYING: return "出牌";
	case doudizhu::ESessionState::SETTLING: return "结算";
	default: return doudizhu::SessionStateName(State);
	}
}

// The bilingual strings the repository ships as `sv_motd` and `sv_welcome`.
// A deployment that still runs them gets the single language variant of the
// receiver instead; anything a server owner wrote is returned untouched. The
// comparison is exact, so the strings have to match
// `src/engine/shared/config_variables.h` byte for byte.
const char *const DEFAULT_MOTD_BILINGUAL =
	"Dou Dizhu v0.0.1-beta23 / DDNet 20.3\n"
	"斗地主服务端模组 / Server-side Dou Dizhu mode\n\n"
	"牌面皮肤由服务端自动下发，无需手动安装。\n"
	"Card skins are downloaded automatically by the server.\n"
	"若牌面显示为默认小人，请按 F1 输入：\n"
	"If cards show as default tees, press F1 and run:\n"
	"cl_skin_download_url https://landminehq.github.io/ddnet-doudizhu/skins/\n\n"
	"皮肤与地图包下载 / Skins + map archive:\n"
	"https://github.com/LandmineHQ/ddnet-doudizhu/releases\n\n"
	"玩法说明与文档 / How to play and docs:\n"
	"https://landminehq.github.io/ddnet-doudizhu/doudizhu/quick-start";
const char *const DEFAULT_WELCOME_BILINGUAL =
	"Dou Dizhu v0.0.1-beta23 / DDNet 20.3 — 进服后按私聊提示完成皮肤加载与验证码。Follow the private chat to load skins and pass the card captcha.";

// One join text of one language. Both the MOTD and the welcome line are built
// here, so the address list of the two can never drift apart. The buffer is
// static because the MOTD is handed to the packer as a pointer; the two callers
// are serialized in the server's snapshot chain, so one buffer is enough.
const char *BuildJoinText(doudizhu::ELanguage Language, bool IsMotd)
{
	static char s_aBuffer[900];
	if(!IsMotd)
	{
		str_format(s_aBuffer, sizeof(s_aBuffer),
			Language == doudizhu::ELanguage::ZH ?
				"%s — 进服后先选择语言，再按私聊提示完成皮肤加载与验证码。" :
				"%s — Choose your language first, then follow the private chat to load skins and pass the card captcha.",
			DOUDIZHU_VERSION_LABEL);
		return s_aBuffer;
	}
	// The client concatenates the configured base and the file name directly.
	// With `cl_download_community_skins 1` it looks up every skin under the
	// community base, the plain ones included, so both addresses are given. Each
	// base comes from its own option when the deployment set one; only an unset
	// pair falls back to the addresses of `version.h`, which are the same ones the
	// repository ships in its configuration.
	const doudizhu::CSkinDownloadUrls Urls = doudizhu::ResolveSkinDownloadUrls(
		g_Config.m_SvDdzSkinDownloadUrl, g_Config.m_SvDdzSkinCommunityDownloadUrl);
	const char *pSkinUrl = Urls.m_HasBase ? Urls.m_aBase : DOUDIZHU_SKIN_URL;
	const char *pCommunityUrl = Urls.m_HasCommunity ? Urls.m_aCommunity : DOUDIZHU_SKIN_COMMUNITY_URL;
	if(Language == doudizhu::ELanguage::ZH)
	{
		str_format(s_aBuffer, sizeof(s_aBuffer),
			"%s\n"
			"斗地主服务端模组\n\n"
			"牌面皮肤由服务端自动下发。若牌面显示为默认小人，请按 F1 输入：\n"
			"cl_skin_download_url %s\n"
			"cl_skin_community_download_url %s\n\n"
			"皮肤与地图包（发布页）：\n"
			"%s\n\n"
			"玩法与文档：\n"
			"%s\n\n"
			"进服后可先选择界面语言，之后也可按 F3 在投票菜单中随时切换。",
			DOUDIZHU_VERSION_LABEL, pSkinUrl, pCommunityUrl, DOUDIZHU_ASSETS_URL, DOUDIZHU_DOCS_URL);
	}
	else
	{
		str_format(s_aBuffer, sizeof(s_aBuffer),
			"%s\n"
			"Server-side Dou Dizhu mode\n\n"
			"Card skins are downloaded automatically. If cards show as default tees, press F1 and run:\n"
			"cl_skin_download_url %s\n"
			"cl_skin_community_download_url %s\n\n"
			"Skins + map archive (Releases):\n"
			"%s\n\n"
			"How to play and docs:\n"
			"%s\n\n"
			"Choose your language on entry, or switch anytime from the F3 vote menu.",
			DOUDIZHU_VERSION_LABEL, pSkinUrl, pCommunityUrl, DOUDIZHU_ASSETS_URL, DOUDIZHU_DOCS_URL);
	}
	return s_aBuffer;
}
} // namespace

CGameControllerDouDizhu::CGameControllerDouDizhu(CGameContext *pGameServer) :
	IGameController(pGameServer)
{
	m_pGameType = "doudizhu";

	doudizhu::CConfig TableConfig;
	TableConfig.m_SeatCount = 3;
	// The stake is a deployment decision, so it comes from the configuration
	// instead of a constant. The session validates both values and the controller
	// only applies a change while the table is in its lobby.
	TableConfig.m_BaseScore = Config()->m_SvDdzBaseScore;
	TableConfig.m_MaxMultiplier = Config()->m_SvDdzMaxMultiplier;
	m_Session.Init(TableConfig);
	if(!doudizhu::HasGlobalExpertModel())
	{
		void *pModelData = nullptr;
		unsigned ModelLen = 0;
		if(GameServer()->Storage()->ReadFile("doudizhu_ai.bin", IStorage::TYPE_ALL, &pModelData, &ModelLen) && pModelData)
		{
			std::string ModelError;
			std::shared_ptr<const doudizhu::CBotNeuralModel> pModel = doudizhu::LoadExpertModelFromMemory(
				static_cast<const uint8_t *>(pModelData), static_cast<size_t>(ModelLen), &ModelError);
			std::free(pModelData);
			if(pModel)
			{
				doudizhu::SetGlobalExpertModel(std::move(pModel));
				log_info("doudizhu", "loaded neural model doudizhu_ai.bin (%u bytes)", ModelLen);
			}
			else
			{
				log_error("doudizhu", "failed to load neural model doudizhu_ai.bin: %s (using minimal safe legal fallback)", ModelError.c_str());
			}
		}
		else
		{
			log_warn("doudizhu", "doudizhu_ai.bin not found; bots using minimal safe legal fallback");
		}
	}
	m_Points = std::make_unique<doudizhu::CPoints>(((CServer *)Server())->DbPool());

	m_ProjectionInput.m_pLookTargetSeat = m_aLookTargetSeat;
	m_ProjectionInput.m_pSelected = nullptr;
	m_ProjectionInput.m_VisibleHandCards = VISIBLE_HAND_CARDS;
	m_ProjectionInput.m_pSeatIdentity = m_aSeatIdentity;
	m_ProjectionInput.m_pSeatPoints = m_aSeatPoints;
	m_ProjectionInput.m_pSeatEmotes = m_aSeatEmotes;

	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_aLookTargetSeat[Seat] = -1;
		m_aLookTarget[Seat] = {};
		m_aSeatIsBot[Seat] = false;
		m_aSeatDelegate[Seat] = false;
		m_aSeatDrivenDisplay[Seat] = false;
		m_aSeatOwnerClient[Seat] = -1;
		m_aSeatPoints[Seat] = 0;
		m_aSeatEmotes[Seat] = EMOTE_NORMAL;
	}
	m_ProjectionInput.m_pSeatIsBot = m_aSeatDrivenDisplay;
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		m_aLastInput[Client] = {};
		m_aLastLoggedAfk[Client] = -1;
		m_aUiFocusHeld[Client] = false;
		m_aTestProjectionLastTick[Client + 1] = -1;
		m_aFlow[Client] = EClientFlow::LOBBY;
		m_aRegion[Client] = doudizhu::ERegion::LOBBY;
		m_aSpectateReturn[Client] = doudizhu::ERegion::LOBBY;
		m_aEmoticonRoutes[Client].Clear();
		for(int Head = 0; Head < doudizhu::CVisualId::CHAT_HEADS; Head++)
		{
			m_aChatHeadId[Client][Head] = -1;
			m_aChatHeadTick[Client][Head] = -1;
			m_aChatHeadSequence[Client][Head] = -1;
		}
		m_aLanguageChosen[Client] = false;
		m_aNextLanguageBroadcastTick[Client] = 0;
		m_aItemWheel[Client].Clear();
		m_aItemNonce[Client] = static_cast<uint32_t>(secure_rand_below(1 << 30));
		m_aItemSequence[Client] = 0;
		m_aItemPending[Client] = false;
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
		m_aLookTarget[Seat] = {};
		// ResetToLobby keeps bot seats ready, because a bot has nobody to press
		// Ready for it. Hand the seat back to the session as a human seat here,
		// so a stale bot does not stay seated and ready across a map reload;
		// FillBots seats bots again when the table actually needs them.
		m_aSeatIsBot[Seat] = false;
		m_aSeatDelegate[Seat] = false;
		m_aSeatDrivenDisplay[Seat] = false;
		m_Session.SetBot(Seat, false);
		ClearSelection(Seat);
		m_aSeatIdentity[Seat] = doudizhu::CVisualIdentity{};
		m_aSeatOwnerName[Seat][0] = '\0';
		m_aSeatOwnerClient[Seat] = -1;
		m_aSeatPoints[Seat] = 0;
		// A map reset ends every countdown: the seats are about to be cleared and
		// a reminder of the previous map would arrive in a fresh lobby.
		CancelAutoReady(Seat);
	}
	// The hand of the previous map cannot be settled any more: its deltas belonged
	// to a session that no longer exists. The bean cache and the write queue of
	// m_Points survive the reset, so nothing already queued is lost.
	m_aHandId[0] = '\0';
	m_aSubmittedHandId[0] = '\0';
	m_HandSettled = false;
	m_HandSettle = doudizhu::CSettleResult{};
	ClearVictoryTrails();
	m_BotThink.Reset();
	m_BotRetryTick = -1;
	m_BotSocial.Reset();
	m_SocialHandIndex = -1;
	m_SocialActionCount = 0;
	m_SocialSettleHandled = false;
	m_TestInputCooldown = 0;
	m_TestInputStep = 0;
	m_TestInputCardCount = 0;
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		m_aTestLobbyCooldown[Client] = 0;
		m_aTestLobbyStep[Client] = 0;
		m_aTestVerificationRound[Client] = 0;
		m_aTestVerificationPickCount[Client] = 0;
		m_aTestVerificationStep[Client] = 0;
		m_aTestVerificationAnswered[Client] = 0;
		m_aTestVerificationWrongDone[Client] = false;
		m_aTestVerificationLastTick[Client] = 0;
		for(int Pick = 0; Pick < doudizhu::VERIFICATION_CODE_LENGTH; Pick++)
			m_aTestVerificationPicks[Client][Pick] = 0;
		m_aTestHandoffDone[Client] = false;
		m_aTestHandoffStep[Client] = 0;
		m_aTestHandoffCooldown[Client] = 0;
		m_aTestSpectatorActionDone[Client] = false;
		m_aTestSpectatorActionStep[Client] = 0;
		m_aTestSpectatorActionCooldown[Client] = 0;
		m_aSpectatorJumpTick[Client] = 0;
		m_aEmoticonRoutes[Client].Clear();
		m_aItemWheel[Client].Clear();
	}
	m_TestProjectionHistoryCount = 0;
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_aSeatEmotes[Seat] = EMOTE_NORMAL;
		m_aBotChoice[Seat] = -1;
	}
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		m_aLastInput[Client] = {};
		m_aFireHeld[Client] = false;
		m_aUiFocusHeld[Client] = false;
		// Old characters were reset above; a fresh one starts from the last raw
		// player input, so re-base on that value instead of clearing to zero.
		RebaseRoomFireFilter(Client);
		m_aInputClickGate[Client].Reset();
		m_aInputHoldGate[Client].Reset();
		EndDrag(Client);
		// A client that has not chosen its language yet stays in the entry
		// language room; once chosen, a client that has not finished loading
		// stays in the resource room; one that finished but has not confirmed
		// stays there too, because READY is not yet a lobby visit. Only an
		// explicit confirmation reaches the lobby.
		m_aFlow[Client] = !m_aLanguageChosen[Client] ? EClientFlow::LANGUAGE :
			(m_ResourceRoom.HasEnteredLobby(Client) || !g_Config.m_SvDdzResourceRoom ? EClientFlow::LOBBY :
				(m_ResourceRoom.IsVerifying(Client) ? EClientFlow::VERIFICATION : EClientFlow::RESOURCE));
		m_aRegion[Client] = RegionForClient(Client);
		m_aNextLanguageBroadcastTick[Client] = 0;
		// A client that was already answering the code gets a fresh challenge and
		// an empty selection: the cards could belong to a snapshot the client never
		// saw, and a partial answer must not survive a map reset. A client that was
		// merely ready starts over with no challenge at all.
		if(m_ResourceRoom.IsVerifying(Client))
			BeginVerificationChallenge(Client);
		else
			m_VerificationRoom.Clear(Client);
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
	// The audio cursors describe a session, so a reset starts a fresh one: a
	// stale hand index or action count would make the first hand of the new map
	// replay the cues of the previous one.
	m_AudioHandIndex = -1;
	m_AudioActionCount = 0;
	m_AudioState = -1;
	m_AudioActingSeat = -1;
	m_AudioLandlordSeat = -1;
	m_AudioLastTimerSec = -1;
	m_AudioSettleCuePending = 0;
	m_AudioSettleCueTick = 0;
	m_AudioSettleCueSent = false;
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
		m_aLastCardSelectSoundTick[Client] = 0;
	m_vPendingNotices.clear();
	m_NoticeHandIndex = -1;
	m_NoticeActionCount = 0;
	for(int Seat = 0; Seat < doudizhu::TABLE_SEATS; Seat++)
		m_apReadyHearts[Seat] = nullptr;
	m_ItemProjectiles.Reset();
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

// Fills m_aVisualId for one viewer. SnapPlayer forwards the stock player object
// of every ingame client so the scoreboard lists everyone, so a projected object
// must never take the id of an occupied client slot: a duplicate ClientInfo or
// PlayerInfo in one snapshot would replace that person's own entry. Only the
// slots the current view can project are mapped; the unused table slots stay -1
// so they do not consume ids that belong to real players.
void CGameControllerDouDizhu::UpdateVisualIds(int ViewerClientId)
{
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
		m_aClientOccupied[Client] = GameServer()->m_apPlayers[Client] != nullptr && Server()->ClientIngame(Client);
	const int ViewerSeat = ViewerClientId >= 0 && ViewerClientId < MAX_CLIENTS ? m_Session.SeatOfClient(ViewerClientId) : -1;
	EVisualView View = EVisualView::SPECTATOR;
	if(ViewerClientId >= 0 && ViewerClientId < MAX_CLIENTS)
	{
		switch(m_aFlow[ViewerClientId])
		{
		case EClientFlow::SEATED:
			View = ViewerSeat >= 0 ? EVisualView::SEATED : EVisualView::SPECTATOR;
			break;
		case EClientFlow::LOBBY:
			View = EVisualView::LOBBY;
			break;
		case EClientFlow::RESOURCE:
			View = EVisualView::RESOURCE;
			break;
		case EClientFlow::VERIFICATION:
			View = EVisualView::VERIFICATION;
			break;
		case EClientFlow::LANGUAGE:
			View = EVisualView::LANGUAGE;
			break;
		case EClientFlow::SPECTATOR:
		default:
			View = EVisualView::SPECTATOR;
			break;
		}
	}
	bool aAllowed[CVisualId::COUNT] = {};
	BuildAllowedVisualSlots(View, ViewerSeat, m_Session.SeatCount(), aAllowed);
	BuildVisualIdMapForSlots(m_aClientOccupied, aAllowed, ViewerClientId, m_aVisualId, doudizhu::ViewProjectsPeople(View));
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
				AnnounceReady(Seat, false);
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
		if(Override < 0)
		Override = Config()->m_SvDdzBotLevel;
	if(Override >= 0)
		return doudizhu::ResolveBotLevel(Override, 0);
	return doudizhu::ResolveBotLevel(-1, static_cast<uint32_t>(secure_rand_below(3)));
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
		if(m_Session.Seat(Other).m_Revealed)
			Observation.m_aPublicHands[Other] = m_Session.Seat(Other).m_Hand;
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
		// A seat the player explicitly toggled to human stays empty, while one
		// toggled to AI stays AI even if sv_ddz_bots is off. Only an unset choice
		// follows sv_ddz_bots. The choice persists across hands until toggled
		// again or the map resets.
		if(!doudizhu::SeatWantsLobbyBot(m_aBotChoice[Seat], Config()->m_SvDdzBots != 0))
			continue;
		m_Session.SetBot(Seat, true);
		m_aSeatIsBot[Seat] = true;
		m_aBotLevel[Seat] = ResolveBotLevel(Seat);
		m_aLookTargetSeat[Seat] = -1;
		m_aLookTarget[Seat] = {};
		ClearSelection(Seat);
		RefreshSeatIdentity(Seat);
		AnnounceReady(Seat, true);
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
	if(Seat < 0 || !IsSeatDriven(Seat))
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
			log_warn("doudizhu", "bot search fallback; seat=%d level=%s state=%s worlds=%d rejected=%d reason=%s",
				Seat, doudizhu::BotLevelName(Level), SessionStateName(State), Decision.m_Worlds,
				Decision.m_RejectedWorlds, doudizhu::BotFallbackReasonName(Decision.m_FallbackReason));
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
	m_aLookTarget[1] = {};
	log_info("doudizhu-test", "look target of seat 1 -> %d tick=%d", m_aLookTargetSeat[1], Server()->Tick());
}

// One shot acceptance press on the table LEAVE. The headless client this
// scaffolding targets cannot send a mouse packet, so the press is synthesised
// here, but it is dispatched through `HandleDirectInput`, which is the same
// function `CGameContext::OnClientDirectInput` calls. Aim, hit test, LEAVE
// dispatch and the seat handoff are therefore the real ones.
//
// The press is three frames over three ticks: aim, fire, release. The frames are
// spread over ticks because `HandleDirectInput` overwrites `m_aLastInput` on
// every call, so two calls in the same tick would compare a frame against
// itself and never see an edge. Only one client runs this: the acceptance driver
// gives the single seat to the lowest client id, and every other client is a
// spectator probe.
void CGameControllerDouDizhu::DriveHandoffForTest(int ClientId)
{
	constexpr int STEP_COOLDOWN = 8;
	constexpr int MAX_STEPS = 150 / STEP_COOLDOWN;

	if(!Config()->m_SvDdzTestHandoff || !Config()->m_SvDdzTestInput)
		return;
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(GameServer()->m_apPlayers[ClientId] == nullptr)
		return;
	if(m_aTestHandoffDone[ClientId])
		return;
	// One seat, one driver. A probe client must keep watching from the spectator
	// view, and the seat belongs to the lowest id so the choice is deterministic.
	if(ClientId != LowestClientId())
		return;
	if(m_Session.State() != ESessionState::PLAYING)
		return;
	if(!IsSeatedClient(ClientId))
		return;
	int &Cooldown = m_aTestHandoffCooldown[ClientId];
	if(Cooldown > 0)
	{
		Cooldown--;
		return;
	}

	const int Seat = m_Session.SeatOfClient(ClientId);
	if(Seat < 0 || Seat >= MAX_SEATS)
	{
		m_aTestHandoffStep[ClientId] = 0;
		Cooldown = STEP_COOLDOWN;
		return;
	}

	// A press that never lands must not retry forever: each attempt is bounded,
	// and a failed attempt is logged once. The acceptance script then reports the
	// missing `test handoff complete` instead of the server spinning silently.
	if(m_aTestHandoffStep[ClientId] > MAX_STEPS)
	{
		log_info("doudizhu-test", "test handoff failed; client_id=%d seat=%d tick=%d", ClientId, Seat, Server()->Tick());
		m_aTestHandoffStep[ClientId] = 0;
		Cooldown = STEP_COOLDOWN;
		return;
	}

	const int Step = m_aTestHandoffStep[ClientId];
	CNetObj_PlayerInput Input = {};
	Input.m_TargetX = round_to_int(CLayout::TABLE_LEAVE_X);
	Input.m_TargetY = round_to_int(CLayout::TABLE_LEAVE_Y);
	// The counter is advanced from the last known value rather than written as a
	// constant: a packet from the real client can land between two frames, and a
	// constant would then read as a backwards jump over several odd values, which
	// `CountInput` reports as a burst of presses.
	const int PrevFire = m_aLastInput[ClientId].m_Fire;
	const int PressFire = (PrevFire & 1) != 0 ? PrevFire + 2 : PrevFire + 1;
	Input.m_Fire = Step == 1 ? PressFire : PrevFire;

	HandleDirectInput(ClientId, &Input);
	log_info("doudizhu-test", "handoff input step=%d client_id=%d seat=%d target=%d,%d fire=%d", Step, ClientId, Seat,
		Input.m_TargetX, Input.m_TargetY, Input.m_Fire);

	// The seat is gone from the client and the server took it over: that pair is
	// exactly what the handoff is supposed to produce.
	if(Step >= 1 && !IsSeatedClient(ClientId) && m_Session.IsHandoff(Seat))
	{
		m_aTestHandoffDone[ClientId] = true;
		m_aTestHandoffStep[ClientId] = 0;
		m_TestInputCooldown = std::max(m_TestInputCooldown, STEP_COOLDOWN);
		log_info("doudizhu-test", "test handoff complete; client_id=%d seat=%d tick=%d", ClientId, Seat, Server()->Tick());
		return;
	}

	m_aTestHandoffStep[ClientId] = (Step + 1) % 3;
	Cooldown = STEP_COOLDOWN;
	// The in-table card driver must not act on the same seat while this press is
	// in flight: it would move the cursor away between the aim and the fire frame.
	m_TestInputCooldown = std::max(m_TestInputCooldown, 24);
}

// One shot pose and emoticon of a watcher, so the spectator avatars have a
// non neutral action to verify. A spectator holds no seat, so every frame goes
// through the lobby input path, which is the same path its real packets use.
//
// Jump is a boolean in the protocol, so the rendered jump is an edge and a short
// window, not a held level: the window is recorded where the raw input arrives.
void CGameControllerDouDizhu::DriveSpectatorActionForTest(int ClientId)
{
	constexpr int STEP_COOLDOWN = 6;
	constexpr int STEPS = 6;

	if(!Config()->m_SvDdzTestHandoff || !Config()->m_SvDdzTestInput)
		return;
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(GameServer()->m_apPlayers[ClientId] == nullptr)
		return;
	if(m_aTestSpectatorActionDone[ClientId])
		return;
	if(m_aFlow[ClientId] != EClientFlow::SPECTATOR)
		return;
	// The handed off seat has to be driven by the server first: the run exists to
	// show that the seat and the lobby thumbnail read as AI after the handoff, and
	// a pose sent before that would be attributed to a different state.
	const int PlayerClientId = LowestClientId();
	if(PlayerClientId < 0 || !m_aTestHandoffDone[PlayerClientId])
		return;
	int &Cooldown = m_aTestSpectatorActionCooldown[ClientId];
	if(Cooldown > 0)
	{
		Cooldown--;
		return;
	}

	const int Step = m_aTestSpectatorActionStep[ClientId];
	CNetObj_PlayerInput Input = {};
	Input.m_TargetX = static_cast<int>(CLayout::OTHER_RIGHT_X);
	Input.m_TargetY = static_cast<int>(CLayout::OTHER_Y);
	// The direction alternates so the projected tee faces left and right in the
	// captured frames. It is a level, not an edge: the projection copies it.
	Input.m_Direction = (Step % 2 == 0) ? 1 : -1;
	Input.m_Jump = Step == 1 ? 1 : 0;
	// Fire never goes odd: an odd counter is a click, and a click on the
	// spectator view presses LEAVE. The pose does not need a button at all.
	Input.m_Fire = m_aLastInput[ClientId].m_Fire & ~1;

	HandleDirectInput(ClientId, &Input);

	// The projection dump is throttled, and a pose lives for a few ticks: force
	// the next snapshot of every watcher to be written, so the captured CSVs hold
	// the action rather than a later neutral frame.
	if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
	{
		for(int Client = 0; Client < MAX_CLIENTS; Client++)
		{
			if(GameServer()->m_apPlayers[Client] == nullptr)
				continue;
			if(m_aFlow[Client] != EClientFlow::SPECTATOR)
				continue;
			m_aTestProjectionLastTick[Client + 1] = -1000;
		}
	}

	// A real client emoticon message, packed the way the stock client packs it
	// (src/game/client/components/emoticon.cpp, CEmoticon::Emote): the message id
	// is the packer type and the payload is one integer. `OnMessage` unpacks it
	// through `PreProcessMsg`, so the routing hook in `OnEmoticonNetMessage` sees
	// exactly the message a connected client would send. Nothing is read from the
	// unpacker here: the handler needs the payload.
	if(Step == 3)
	{
		CMsgPacker Packer(NETMSGTYPE_CL_EMOTICON);
		Packer.AddInt(EMOTICON_EXCLAMATION);
		CUnpacker Unpacker;
		Unpacker.Reset(Packer.Data(), Packer.Size());
		GameServer()->OnMessage(NETMSGTYPE_CL_EMOTICON, &Unpacker, ClientId);
		log_info("doudizhu-test", "spectator emoticon sent; client_id=%d emoticon=%d tick=%d", ClientId,
			EMOTICON_EXCLAMATION, Server()->Tick());
	}

	log_info("doudizhu-test", "spectator pose step=%d client_id=%d direction=%d jump=%d fire=%d", Step, ClientId,
		Input.m_Direction, Input.m_Jump, Input.m_Fire);

	if(Step + 1 >= STEPS)
	{
		m_aTestSpectatorActionDone[ClientId] = true;
		m_aTestSpectatorActionStep[ClientId] = 0;
		log_info("doudizhu-test", "spectator action driven; client_id=%d direction=%d jump=%d tick=%d", ClientId,
			Input.m_Direction, Input.m_Jump, Server()->Tick());
		return;
	}
	m_aTestSpectatorActionStep[ClientId] = Step + 1;
	Cooldown = STEP_COOLDOWN;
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
	// Seat phase buttons always sit on the central row, so this driver uses the
	// plain offset; only the lobby driver has to follow the view dependent LEAVE.
	CLayout::ButtonOffset(ButtonSlot, &TargetX, &TargetY);

	CNetObj_PlayerInput Input = {};
	Input.m_TargetX = round_to_int(TargetX);
	Input.m_TargetY = round_to_int(TargetY);
	// Same counter rule as the lobby driver: the press has to land on an odd
	// value derived from the last known one, so a packet from the real client in
	// between can never turn the frame into a backwards jump.
	const int PrevFire = m_aLastInput[ClientId].m_Fire;
	const int PressFire = (PrevFire & 1) != 0 ? PrevFire + 2 : PrevFire + 1;
	Input.m_Fire = m_TestInputStep == 1 ? PressFire : PrevFire;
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
	// The counter is advanced from the last known value rather than written as a
	// constant, for the same reason as the button driver: a packet from the real
	// client can land between two frames, and a constant would then read as a
	// backwards jump over several odd values, which `CountInput` reports as a
	// burst of presses.
	const int PrevFire = m_aLastInput[ClientId].m_Fire;
	Input.m_Fire = Fire ? ((PrevFire & 1) != 0 ? PrevFire + 2 : PrevFire + 1) : PrevFire;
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
	// The stake is read from the configuration on every tick; the session only
	// accepts it between hands, so a running hand keeps the stake it announced.
	m_Session.SetStakeConfig(Config()->m_SvDdzBaseScore, Config()->m_SvDdzMaxMultiplier);
	if(m_Points != nullptr)
	{
		const int NowTick = Server()->Tick();
		m_Points->Tick(NowTick);
		for(int Client = 0; Client < MAX_CLIENTS; Client++)
		{
			if(GameServer()->m_apPlayers[Client] == nullptr)
				continue;
			// The beans belong to the name, so a rename has to rebind the cache:
			// otherwise the new name would inherit the total of the old one.
			const char *pName = Server()->ClientName(Client);
			if(str_comp(m_Points->BoundName(Client), pName) != 0)
				m_Points->Load(Client, pName, NowTick);
		}
		// Answers of `/points` and `/rank` are plain server lines: they are a
		// reply the player asked for, not guidance of the game type.
		while(true)
		{
			int MsgClient = -1;
			char aEnglish[256];
			char aChinese[256];
			if(!m_Points->TakeMessage(&MsgClient, aEnglish, sizeof(aEnglish), aChinese, sizeof(aChinese)))
				break;
			if(MsgClient < 0 || MsgClient >= MAX_CLIENTS || GameServer()->m_apPlayers[MsgClient] == nullptr)
				continue;
			SayLang(MsgClient, aEnglish, aChinese);
		}
		ProcessItemResults();
	}
	TickItemProjectiles(Server()->Tick());
	const doudizhu::ESessionState PreviousState = m_Session.State();
	m_Session.Tick();
	// A player action can deal the next hand without a controller tick in between,
	// so the owners are captured right after the session moved. The second call
	// below the drivers is idempotent.
	CaptureHandOwners();

	// Resource room. A client that presses LOAD watches the list fill. When the
	// last entry has settled the room is done, but the client stays in it and is
	// offered the JOIN button: nothing teleports a player out of the room. The
	// state is kept per connection across respawn and settlement, and only a
	// disconnect clears it.
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		if(GameServer()->m_apPlayers[Client] == nullptr || !Server()->ClientIngame(Client))
			continue;
		// Until the client picks its interface language in the entry room, the
		// resource room has not started: no reveal, no ForceReady and no skin
		// URL reminders yet.
		if(!m_aLanguageChosen[Client])
		{
			if(m_aFlow[Client] == EClientFlow::LANGUAGE)
				SendLanguageBroadcast(Client);
			continue;
		}
		if(Config()->m_SvDdzResourceRoom)
		{
			if(m_ResourceRoom.Tick(Client, Server()->Tick()))
			{
			SayLang(Client, "doudizhu: resources ready. Click VERIFY to answer the card code.",
				"斗地主：资源已就绪，点「验证」回答验证码。");
			PlayMapSound(Client, doudizhu::ESound::ROOM_READY);
				log_info("doudizhu", "resource load done; client_id=%d", Client);
				if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
					log_info("doudizhu-test", "resource load done; client_id=%d tick=%d", Client, Server()->Tick());
			}
			SendSkinReminder(Client);
		}
		else if(!m_ResourceRoom.HasEnteredLobby(Client))
		{
			// With the room disabled there is nothing to load, so the connection is
			// treated as prepared and already in the lobby from the first tick on.
			m_ResourceRoom.ForceReady(Client);
		}
	}

	// Leaving the settlement returns every seated human to the lobby. The seats
	// themselves are released here rather than in the session, because the session
	// keeps the score: only the client binding and the cards of the finished hand
	// are dropped. Handed off seats already had their temporary handoff and bot
	// flags cleared by EndHandToLobby; SyncReleasedHandoffSeats below completes
	// their controller-side release so FillBots can either refill a normal
	// joinable AI seat or leave the chair empty.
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
			SayLang(ClientId, "doudizhu: hand finished. Click JOIN for the next hand, or SPECTATE to watch.",
				"斗地主：本局结束。点「加入」开始下一局，或点「旁观」观看。");
		}
		// A watcher holds no seat, so the loop above never sees it. Leaving the
		// settlement ends the hand for the whole table, so a watcher goes to the
		// lobby with the players and can SPECTATE the next hand from there. Anything
		// that is not a spectator right now (resource room, code room, an already
		// returned lobby client) is left untouched, and the seated clients above
		// have already been switched to LOBBY, so this never moves one twice.
		for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
		{
			if(GameServer()->m_apPlayers[ClientId] == nullptr)
				continue;
			if(m_aFlow[ClientId] != EClientFlow::SPECTATOR)
				continue;
			MoveClientToLobby(ClientId);
			SayLang(ClientId, "doudizhu: hand finished. Click JOIN for the next hand, or SPECTATE to watch.",
				"斗地主：本局结束。点「加入」开始下一局，或点「旁观」观看。");
			log_info("doudizhu", "spectator returned; client_id=%d tick=%d", ClientId, Server()->Tick());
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
		// The one shot handoff press runs before the card driver: the press changes
		// which flow the client is in, and the card driver only acts on a seat.
		for(int Client = 0; Client < MAX_CLIENTS; Client++)
		{
			if(GameServer()->m_apPlayers[Client] == nullptr)
				continue;
			DriveHandoffForTest(Client);
		}
		DriveInputForTest();
		// A client that holds no seat is driven through the lobby flow instead.
		// Both drivers are gated by the same switch but keep separate pacing, so
		// one client can walk LOAD, JOIN and then the table without a stall.
		for(int Client = 0; Client < MAX_CLIENTS; Client++)
		{
			if(GameServer()->m_apPlayers[Client] == nullptr)
				continue;
			DriveLobbyEntryForTest(Client);
			// The watcher pose is driven after the lobby flow has settled it in
			// the spectator view, and only once the seat handoff was observed: the
			// run is about the state after the handoff, not before it.
			DriveSpectatorActionForTest(Client);
		}
	}

	// The automatic ready countdown of every seat runs before the bot fill and the
	// lobby start, so a seat that becomes ready on this tick can start the hand on
	// the same tick instead of waiting for the next one.
	TickAutoReady();
	SyncReleasedHandoffSeats();

	// Server driven seats, for a table that a single human plays alone and for a
	// seat whose client left in the middle of a hand. The fill only happens in
	// LOBBY and never while the acceptance driver is on, so the two mechanisms
	// cannot drive the same seat.
	if(!Config()->m_SvDdzTestAuto)
	{
		FillBots();
		StartHandWhenLobbyReady();
		char aBotError[128] = "";
		const doudizhu::ESessionState BeforeBot = m_Session.State();
		DriveBotSeat(aBotError, sizeof(aBotError));
		if(BeforeBot != ESessionState::LOBBY && m_Session.State() == ESessionState::LOBBY)
		{
			// A bidding round can return straight to LOBBY when the redeal cap
			// is hit on a bot pass; finish releasing any handed off seat in the
			// same tick so the next snapshot immediately offers JOIN.
			SyncReleasedHandoffSeats();
			FillBots();
		}
	}

	// A hand can start inside this tick's drivers (auto ready, bot fill or the
	// acceptance driver), after the capture at the top of Tick already ran.
	// Capture again so the hand identity, owners and the cleared victory trail
	// are in place before any snapshot of this tick is built.
	CaptureHandOwners();

	// The flow of every client has to follow the facts after the session moved:
	// a seat that was just taken or released, a room that just finished loading
	// and a hand that just settled all change what the client has to see.
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		CPlayer *pPlayer = GameServer()->m_apPlayers[Client];
		if(pPlayer == nullptr)
			continue;
		if(!Server()->ClientIngame(Client))
		{
			// A rejoining client keeps its CPlayer/CCharacter while STATE_CONNECTING;
			// neutralize it every tick so it cannot collide invisibly in a walkable room.
			ClearItemWheel(Client);
			if(CCharacter *pChr = pPlayer->GetCharacter())
			{
				UpdateCharacterInteraction(pChr, m_aFlow[Client]);
				pChr->ResetHook();
				GameServer()->m_World.ReleaseHooked(Client);
				pChr->ResetInput();
				pChr->SetVelocity(vec2(0.0f, 0.0f));
			}
			continue;
		}
		if(pPlayer->GetTeam() == TEAM_SPECTATORS)
		{
			ClearItemWheel(Client);
			if(pPlayer->GetCharacter() != nullptr)
				pPlayer->KillCharacter(WEAPON_GAME, false);
			continue;
		}
		RefreshFlow(Client);
		if(CCharacter *pChr = pPlayer->GetCharacter())
			UpdateCharacterInteraction(pChr, m_aFlow[Client]);
	}
	UpdateSeatIdentities();
	if(PreviousState != ESessionState::LOBBY && m_Session.State() == ESessionState::LOBBY)
	{
		// A hand returned to the lobby (settlement or a redeal cap): close every
		// open item wheel so no wheel outlives the table it was opened on.
		for(int Client = 0; Client < MAX_CLIENTS; Client++)
			ClearItemWheel(Client);
	}
	UpdateSpectatorVisuals();
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		CPlayer *pPlayer = GameServer()->m_apPlayers[Client];
		if(pPlayer == nullptr || !Server()->ClientIngame(Client) || pPlayer->GetTeam() == TEAM_SPECTATORS)
		{
			ClearItemWheel(Client);
			continue;
		}
		if(m_aFlow[Client] == EClientFlow::SEATED || m_aFlow[Client] == EClientFlow::SPECTATOR)
			UpdateItemWheelHover(Client, Server()->Tick(), false);
		else
			ClearItemWheel(Client);
	}
	UpdateReadyHearts();
	// A hand that settled in this tick is queued before the flows are reconciled:
	// the settlement does not depend on a view, and a client that is moved back to
	// the lobby in this tick must already have its own delta queued.
	FlushPointsSettlement();
	// The hand identity is only forgotten after the write queue accepted it. A
	// hand that could not be queued keeps its id, so the next tick retries
	// instead of losing the deltas.
	if(m_Session.State() == ESessionState::LOBBY && m_aSubmittedHandId[0] != '\0' &&
		str_comp(m_aSubmittedHandId, m_aHandId) == 0)
		m_aHandId[0] = '\0';
	// The audio pass runs after every driver of this tick and after the flows were
	// reconciled, so what it compares against the previous tick is the final
	// session of this one: a hand started by a bot, an action applied by a timeout
	// and a seat taken by a human all produce the same cues as a click would.
	UpdateSessionAudio();
	UpdateSessionNotices();
	UpdateBotSocial();
	FlushNotices();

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

	// Keep every fixed composition on its anchor. The local character is the only
	// one the client renders and it is what the projection geometry of the table
	// and of the spectator view is measured from, so those two views are pinned
	// every tick. The resource room and the lobby are places the player walks in:
	// their projection is anchored to the region, not to the tee, and pinning the
	// tee there is exactly what used to make movement impossible.
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		CPlayer *pPlayer = GameServer()->m_apPlayers[Client];
		if(pPlayer == nullptr || !Server()->ClientIngame(Client) || pPlayer->GetTeam() == TEAM_SPECTATORS)
			continue;
		if(FlowAllowsMovement(m_aFlow[Client]))
			continue;
		// The spectator view is fixed even when the client has no character yet:
		// PlaceCharacter respawns it on the table anchor.
		PlaceCharacter(Client);
	}

	// Acceptance sampling. Both lines are written only when a run asked for the
	// dump directory, so a normal server logs nothing extra. There is no grounded
	// flag in CCharacterCore (MoveBox keeps it local, gamecore.cpp:547), so the
	// sample carries the position and the vertical speed and the analysis decides
	// from those whether the tee is standing on the floor.
	const bool TestLog = Config()->m_SvDdzTestProjectionDir[0] != '\0';
	const bool MotionTick = TestLog && Server()->Tick() % 10 == 0;
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		CPlayer *pPlayer = GameServer()->m_apPlayers[Client];
		if(pPlayer == nullptr)
			continue;
		// The AFK clock is a state the run has to see change, not a value it can
		// poll from a snapshot: a client that goes AFK and comes back must leave a
		// trace in the log, and so must the first observed state of a connection.
		const int Afk = pPlayer->IsAfk() ? 1 : 0;
		if(TestLog && m_aLastLoggedAfk[Client] != Afk)
		{
			m_aLastLoggedAfk[Client] = Afk;
			log_info("doudizhu-test", "afk change; client_id=%d afk=%d tick=%d", Client, Afk, Server()->Tick());
		}
		if(!MotionTick)
			continue;
		const CCharacter *pCharacter = pPlayer->GetCharacter();
		if(pCharacter == nullptr)
		{
			log_info("doudizhu-test", "room motion; client_id=%d flow=%d x=nan y=nan vel_x=nan vel_y=nan jumped=-1 direction=0 jump=0 afk=%d paused=0 player_paused=%d world_paused=%d core_registered=0",
				Client, static_cast<int>(m_aFlow[Client]), Afk, pPlayer->IsPaused() != 0 ? 1 : 0,
				GameServer()->m_World.m_Paused ? 1 : 0);
			continue;
		}
		const CCharacterCore *pCore = pCharacter->Core();
		// The physics sample also carries what the simulation actually saw. A tee
		// that reports zero speed while its core input still has a direction means
		// the input never reached the core, not that the floor stopped it; a tee
		// whose feet are not solid is falling and must show a vertical speed. Both
		// cases look identical in position alone, which is why they are logged.
		const vec2 Feet(pCore->m_Pos.x, pCore->m_Pos.y + CCharacterCore::PhysicalSize() / 2.0f);
		log_info("doudizhu-test",
			"room motion; client_id=%d flow=%d x=%.2f y=%.2f vel_x=%.3f vel_y=%.3f jumped=%d direction=%d jump=%d afk=%d"
			" in_dir=%d in_jump=%d in_flags=%d paused=%d player_paused=%d frozen=%d deep=%d live=%d"
			" super=%d invincible=%d world_paused=%d on_ground=%d feet_solid=%d core_registered=%d gravity=%.2f",
			Client, static_cast<int>(m_aFlow[Client]), pCore->m_Pos.x, pCore->m_Pos.y,
			pCore->m_Vel.x, pCore->m_Vel.y, pCore->m_Jumped, pCore->m_Direction,
			pCore->m_Input.m_Jump & 1, Afk,
			pCore->m_Input.m_Direction, pCore->m_Input.m_Jump & 1, pCore->m_Input.m_PlayerFlags,
			pCharacter->IsPaused() ? 1 : 0, pPlayer->IsPaused() != 0 ? 1 : 0,
			pCharacter->m_FreezeTime, pCore->m_DeepFrozen ? 1 : 0, pCore->m_LiveFrozen ? 1 : 0,
			pCore->m_Super ? 1 : 0, pCore->m_Invincible ? 1 : 0,
			GameServer()->m_World.m_Paused ? 1 : 0,
			GameServer()->Collision()->IsOnGround(pCore->m_Pos, CCharacterCore::PhysicalSize()) ? 1 : 0,
			GameServer()->Collision()->CheckPoint(Feet) ? 1 : 0,
			GameServer()->m_World.m_Core.m_apCharacters[Client] == pCore ? 1 : 0,
			static_cast<float>(pCore->m_Tuning.m_Gravity));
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

int CGameControllerDouDizhu::LowestClientId() const
{
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		if(GameServer()->m_apPlayers[Client] != nullptr)
			return Client;
	}
	return -1;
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
		SayLang(ClientId, "doudizhu: click LOAD and let the resource list finish before joining.",
			"斗地主：请先点「加载」，等资源列表加载完成再入座。");
		PlayMapSound(ClientId, doudizhu::ESound::UI_INVALID);
		log_info("doudizhu", "join refused, resources not ready; client_id=%d", ClientId);
		return false;
	}
	if(Config()->m_SvDdzResourceRoom && !m_ResourceRoom.HasEnteredLobby(ClientId))
	{
		// Loaded but still standing in the resource room: JOIN there only
		// confirms the entry, and the lobby offers its own JOIN afterwards.
		log_info("doudizhu", "join refused, lobby not entered; client_id=%d", ClientId);
		return false;
	}

	if(m_Session.State() != ESessionState::LOBBY)
	{
		SayLang(ClientId, "doudizhu: a hand is in progress. Click SPECTATE to watch, or wait for the next lobby.",
			"斗地主：本局正在进行。点「旁观」观看，或等待下一局。");
		PlayMapSound(ClientId, doudizhu::ESound::UI_INVALID);
		log_info("doudizhu", "join refused, hand running; client_id=%d state=%s", ClientId, SessionStateName(m_Session.State()));
		return false;
	}

	const int Seat = m_Session.PickJoinableSeat();

	if(Seat < 0)
	{
		SayLang(ClientId, "doudizhu: no free seat. Click SPECTATE to watch.",
			"斗地主：没有空座位。点「旁观」观看。");
		PlayMapSound(ClientId, doudizhu::ESound::UI_INVALID);
		log_info("doudizhu", "join failed, no free seat; client_id=%d state=%s", ClientId, SessionStateName(m_Session.State()));
		return false;
	}

	if(m_Session.IsBot(Seat))
	{
		m_Session.SetBot(Seat, false);
		log_info("doudizhu", "bot retired; seat=%d client_id=%d", Seat, ClientId);
	}
	m_aSeatIsBot[Seat] = false;
	m_aSeatDelegate[Seat] = false;
	m_aSeatDrivenDisplay[Seat] = false;
	m_BotSocial.ClearSeat(Seat);
	// Keep m_aBotChoice[Seat]: a human joining this seat must not erase the
	// lobby AI/human toggle, which persists across hands until toggled again or
	// the map resets.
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
	m_aLookTarget[Seat] = {};
	ClearSelection(Seat);
	RefreshSeatIdentity(Seat);
	EndDrag(ClientId);
	m_aFireHeld[ClientId] = false;
	// The seat is not a view: the client now sees the table.
	SetFlow(ClientId, EClientFlow::SEATED);
	PlaceCharacter(ClientId);
	EmitSeatEffect(Seat, ClientId, 0);

	SendStatus(ClientId);
	// The table readies a player who took a seat and walked away, so a hand cannot
	// be held up by somebody who never pressed the button. Taking the seat cleared
	// its ready flag, so the hand waits for this countdown or for a manual press.
	StartAutoReady(Seat);

	PlayMapSound(ClientId, doudizhu::ESound::SEAT_JOIN);
	log_info("doudizhu", "seat assigned; client_id=%d seat=%d", ClientId, Seat);
	return true;
}

void CGameControllerDouDizhu::OnPlayerConnect(CPlayer *pPlayer)
{
	IGameController::OnPlayerConnect(pPlayer);

	const int ClientId = pPlayer->GetCid();
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	const auto AnnounceJoin = [&]() {
		if(Server()->ClientPrevIngame(ClientId))
			return;
		char aBuf[512];
		str_format(aBuf, sizeof(aBuf), "'%s' entered and joined the %s", Server()->ClientName(ClientId),
			GetTeamName(pPlayer->GetTeam()));
		GameServer()->SendChat(-1, TEAM_ALL, aBuf, -1);
	};

	// A new connection never inherits the sparkle trail of a previous occupant
	// of this client id; eligibility belongs to the connection, not to a name.
	ClearVictoryTrail(ClientId);
	// A reconnecting client starts from a clean input edge state: an edge left
	// over from the previous connection would fire a click on the first frame.
	EndDrag(ClientId);
	m_aFireHeld[ClientId] = false;
	m_aUiFocusHeld[ClientId] = false;
	m_aLastInput[ClientId] = {};
	m_aRoomFireFilter[ClientId].Reset();
	// Nothing was reported for this connection yet, so its first state is logged.
	m_aLastLoggedAfk[ClientId] = -1;
	m_aLastCardSelectSoundTick[ClientId] = 0;
	m_aInputClickGate[ClientId].Reset();
	m_aInputHoldGate[ClientId].Reset();
	m_aLookTargetSeat[0] = -1;
	m_ResourceRoom.Clear(ClientId);
	m_VerificationRoom.Clear(ClientId);
	// The press phase of the lobby driver belongs to this connection: a stale
	// half press would otherwise fire on the first frame of the next client that
	// is handed the same id.
	m_aTestLobbyCooldown[ClientId] = 0;
	m_aTestLobbyStep[ClientId] = 0;
	m_aTestLobbySeen[ClientId] = 0;
	m_aTestVerificationRound[ClientId] = 0;
	m_aTestVerificationPickCount[ClientId] = 0;
	m_aTestVerificationStep[ClientId] = 0;
	m_aTestVerificationAnswered[ClientId] = 0;
	m_aTestVerificationWrongDone[ClientId] = false;
	m_aTestVerificationLastTick[ClientId] = 0;
	for(int Pick = 0; Pick < doudizhu::VERIFICATION_CODE_LENGTH; Pick++)
		m_aTestVerificationPicks[ClientId][Pick] = 0;
	// The one shot acceptance actions belong to this connection as well: a stale
	// done flag would keep the handoff press from ever running for the next client
	// that is handed the same id, and a stale step would start mid press.
	m_aTestHandoffDone[ClientId] = false;
	m_aTestHandoffStep[ClientId] = 0;
	m_aTestHandoffCooldown[ClientId] = 0;
	m_aTestSpectatorActionDone[ClientId] = false;
	m_aTestSpectatorActionStep[ClientId] = 0;
	m_aTestSpectatorActionCooldown[ClientId] = 0;
	m_aSpectatorJumpTick[ClientId] = 0;
	// The emoticon route cache of the previous connection names objects of a
	// snapshot this client never received.
	m_aEmoticonRoutes[ClientId].Clear();
	m_aSpectateReturn[ClientId] = doudizhu::ERegion::LOBBY;
	// A new connection starts from its reported country. A manual choice of the
	// previous player on this client id must not survive.
	m_aLanguageOverride[ClientId] = false;
	m_aLanguage[ClientId] = doudizhu::LanguageForCountry(Server()->ClientCountry(ClientId));
	for(int Head = 0; Head < CVisualId::CHAT_HEADS; Head++)
	{
		m_aChatHeadId[ClientId][Head] = -1;
		m_aChatHeadTick[ClientId][Head] = -1;
		m_aChatHeadSequence[ClientId][Head] = -1;
	}
	for(int Index = 0; Index < MAX_QUEUED_CHATS; Index++)
	{
		m_aQueuedChat[Index].m_aPending[ClientId] = false;
		m_aQueuedChat[Index].m_aSent[ClientId] = true;
	}
	// The beans belong to the exact name, so the cache is bound here and the read
	// runs in the database thread. A new connection on a reused client id starts
	// from its own name, never from the total of the previous occupant.
	if(m_Points != nullptr)
		m_Points->Load(ClientId, Server()->ClientName(ClientId), Server()->Tick());

	if(Server()->IsSixup(ClientId))
	{
		pPlayer->SetTeam(TEAM_SPECTATORS, false);
		AnnounceJoin();
		SayLang(ClientId, "doudizhu currently requires a DDNet 0.6 client.", "斗地主目前需要 DDNet 0.6 客户端。");
		return;
	}

	// The table projects more objects than an old client can address. A client
	// that does not support the server maximum would read those ids as other
	// players, so it watches instead of taking a seat.
	if(!Server()->ClientSupportsServerMaxClients(ClientId))
	{
		pPlayer->SetTeam(TEAM_SPECTATORS, false);
		AnnounceJoin();
		SayLang(ClientId, "doudizhu needs a DDNet client that supports 128 players.", "斗地主需要支持 128 人的 DDNet 客户端。");
		log_info("doudizhu", "client rejected, no 128 player support; client_id=%d", ClientId);
		return;
	}

	// The lobby keeps the client in the game, not on the spectator team. A
	// spectator has no local character, and the client only draws its own tee
	// from that character, so the client would have nothing to aim from and no
	// cursor to press the lobby buttons with.
	pPlayer->SetTeam(TEAM_RED, false);
	AnnounceJoin();
	Teams().SetForceCharacterTeam(ClientId, TEAM_SUPER);

	// A fresh connection is a player who is there. The stock default marks a
	// joining client AFK until it sends its first changed input, which left the
	// resource room and the lobby showing a sleeping tee. The stock timeout is
	// untouched: real inactivity still reaches AFK through AfkTimer().
	pPlayer->SetInitialAfk(false);
	if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
		log_info("doudizhu-test", "client activity init; client_id=%d afk=%d tick=%d", ClientId, pPlayer->IsAfk() ? 1 : 0, Server()->Tick());

	// Every accepted client enters the language selection room first, with the
	// two countryball options and the broadcast prompt. Only after choosing a
	// language does it proceed to the resource room (or the lobby if disabled).
	m_aLanguageChosen[ClientId] = false;
	m_aNextLanguageBroadcastTick[ClientId] = 0;
	m_aItemWheel[ClientId].Clear();
	m_ItemProjectiles.ClearViewer(ClientId);
	m_aItemNonce[ClientId] = static_cast<uint32_t>(secure_rand_below(1 << 30));
	m_aItemSequence[ClientId] = 0;
	m_aItemPending[ClientId] = false;
	SetFlow(ClientId, EClientFlow::LANGUAGE);
	PlaceCharacter(ClientId);
	SendLanguageBroadcast(ClientId);
	log_info("doudizhu", "language room enter; client_id=%d", ClientId);
}

void CGameControllerDouDizhu::OnPlayerDisconnect(CPlayer *pPlayer, const char *pReason)
{
	const int ClientId = pPlayer->GetCid();
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
	{
		IGameController::OnPlayerDisconnect(pPlayer, pReason);
		return;
	}

	// Disconnecting ends the sparkle trail immediately. Clearing before the
	// handoff keeps a server-finished seat from awarding this connection later.
	ClearVictoryTrail(ClientId);

	// A seat that a client leaves mid hand is finished by the server, so the
	// remaining players keep a running table. The handoff keeps the hand, the seat
	// number and the turn clock, and the controller drives the seat from then on.
	const int Seat = m_Session.SeatOfClient(ClientId);
	if(Seat >= 0)
	{
		if(m_aFlow[ClientId] == EClientFlow::SEATED || m_Session.State() != ESessionState::LOBBY)
			EmitSeatEffect(Seat, ClientId, 1);
		HandOffSeat(ClientId, Seat);
	}
	m_aItemWheel[ClientId].Clear();
	m_ItemProjectiles.ClearViewer(ClientId);
	m_aItemPending[ClientId] = false;

	// The cache binding belongs to the connection: a later occupant of this client
	// id must not inherit the beans of the previous name. A settlement that is
	// already queued keeps running in the write queue of m_Points.
	if(m_Points != nullptr)
		m_Points->Disconnect(ClientId);

	// The loading state and the flow belong to the connection.
	m_ResourceRoom.Clear(ClientId);
	m_VerificationRoom.Clear(ClientId);
	m_aTestLobbyCooldown[ClientId] = 0;
	m_aTestLobbyStep[ClientId] = 0;
	m_aTestLobbySeen[ClientId] = 0;
	m_aTestVerificationRound[ClientId] = 0;
	m_aTestVerificationPickCount[ClientId] = 0;
	m_aTestVerificationStep[ClientId] = 0;
	m_aTestVerificationAnswered[ClientId] = 0;
	m_aTestVerificationWrongDone[ClientId] = false;
	m_aTestVerificationLastTick[ClientId] = 0;
	for(int Pick = 0; Pick < doudizhu::VERIFICATION_CODE_LENGTH; Pick++)
		m_aTestVerificationPicks[ClientId][Pick] = 0;
	m_aTestHandoffDone[ClientId] = false;
	m_aTestHandoffStep[ClientId] = 0;
	m_aTestHandoffCooldown[ClientId] = 0;
	m_aTestSpectatorActionDone[ClientId] = false;
	m_aTestSpectatorActionStep[ClientId] = 0;
	m_aTestSpectatorActionCooldown[ClientId] = 0;
	m_aSpectatorJumpTick[ClientId] = 0;
	m_aEmoticonRoutes[ClientId].Clear();
	SetFlow(ClientId, EClientFlow::LOBBY);
	m_aSpectateReturn[ClientId] = doudizhu::ERegion::LOBBY;
	// The manual language choice belongs to the connection that made it; the
	// next player handed this client id starts from their own country again.
	m_aLanguageOverride[ClientId] = false;
	m_aLanguage[ClientId] = doudizhu::ELanguage::EN;
	m_aLanguageChosen[ClientId] = false;
	m_aNextLanguageBroadcastTick[ClientId] = 0;
	for(int Head = 0; Head < CVisualId::CHAT_HEADS; Head++)
	{
		m_aChatHeadId[ClientId][Head] = -1;
		m_aChatHeadTick[ClientId][Head] = -1;
		m_aChatHeadSequence[ClientId][Head] = -1;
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
	m_aUiFocusHeld[ClientId] = false;
	m_aLastInput[ClientId] = {};
	m_aRoomFireFilter[ClientId].Reset();
	// Nothing was reported for this connection yet, so its first state is logged.
	m_aLastLoggedAfk[ClientId] = -1;
	m_aInputClickGate[ClientId].Reset();
	m_aInputHoldGate[ClientId].Reset();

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
	UpdateCharacterInteraction(pChr, ClientId >= 0 && ClientId < MAX_CLIENTS ? m_aFlow[ClientId] : EClientFlow::LOBBY);
	pChr->SetActiveWeapon(WEAPON_HAMMER);
	// The new character starts from the last raw player input. Re-base the room
	// filter on that accepted counter so the first filtered packet is not read as
	// a wrapping press edge.
	if(ClientId >= 0 && ClientId < MAX_CLIENTS)
		m_aRoomFireFilter[ClientId].ContinueFrom(pChr->GetLatestInputFire());
}

void CGameControllerDouDizhu::UpdateCharacterInteraction(CCharacter *pChr, EClientFlow Flow) const
{
	if(pChr == nullptr)
		return;
	CPlayer *pPlayer = pChr->GetPlayer();
	const int ClientId = pPlayer != nullptr ? pPlayer->GetCid() : -1;
	const bool ClientIngame = ClientId >= 0 && ClientId < MAX_CLIENTS && Server()->ClientIngame(ClientId);
	const bool IsSpectatorTeam = pPlayer != nullptr && pPlayer->GetTeam() == TEAM_SPECTATORS;
	const bool Walkable = doudizhu::IsWalkableCharacterInteraction(ClientIngame, IsSpectatorTeam, FlowAllowsMovement(Flow));
	// The two walkable rooms let players collide and use hook, hammer and gun; the
	// table, spectator, verification, language, spectator-team and rejoining views
	// stay fixed and harmless.
	pChr->SetCollisionDisabled(!Walkable);
	pChr->SetHammerHitDisabled(!Walkable);
	// CProjectile::Tick gates WEAPON_GUN character hits on GrenadeHitDisabled().
	pChr->SetGrenadeHitDisabled(!Walkable);
	pChr->SetHookHitDisabled(!Walkable);
	pChr->SetShotgunHitDisabled(true);
	pChr->SetLaserHitDisabled(true);
	pChr->SetInvincible(true);
	if(Walkable)
	{
		pChr->GiveWeapon(WEAPON_HAMMER, false);
		pChr->GiveWeapon(WEAPON_GUN, false);
	}
	else
	{
		// Remove weapon inventory in fixed views without mutating m_ActiveWeapon,
		// so no SOUND_WEAPON_SWITCH fires and returning to a walkable room keeps
		// the previously equipped weapon.
		for(int Weapon = 0; Weapon < NUM_WEAPONS; Weapon++)
			pChr->SetWeaponGot(Weapon, false);
	}
}

bool CGameControllerDouDizhu::CanSpawn(int Team, vec2 *pOutPos, int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	if(!doudizhu::CanSpawnControllerCharacter(Server()->ClientIngame(ClientId), Team == TEAM_SPECTATORS,
		   Server()->IsSixup(ClientId), Server()->ClientSupportsServerMaxClients(ClientId)))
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
	// Only a seat the client still owns can be left. A seat handed to the server
	// no longer belongs to this client, so a kill after a handoff must not release
	// the AI seat or hand it off a second time.
	if(Seat >= 0 && IsSeatedClient(ClientId))
	{
		LeaveSeat(ClientId, Seat);
		return true;
	}
	if(m_aFlow[ClientId] == EClientFlow::SPECTATOR)
	{
		m_aSpectateReturn[ClientId] = doudizhu::ERegion::LOBBY;
		SetFlow(ClientId, EClientFlow::LOBBY);
		PlaceCharacter(ClientId);
		SayLang(ClientId, "doudizhu: you left the spectator view.", "斗地主：已退出旁观。");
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
			str_copy(pErrorReason, doudizhu::Text(LanguageFor(NotThisId), "A seated player cannot change team.",
												  "已入座的玩家不能切换队伍。"),
				ErrorReasonSize);
		return false;
	}

	if(pErrorReason != nullptr && ErrorReasonSize > 0)
		str_copy(pErrorReason, doudizhu::Text(LanguageFor(NotThisId), "Spectate to watch. Seats are assigned when you connect.",
												  "请旁观观看，座位在进服时分配。"),
			ErrorReasonSize);
	return false;
}

int CGameControllerDouDizhu::SnapPlayerScore(int SnappingClient, CPlayer *pPlayer)
{
	(void)SnappingClient;
	if(pPlayer == nullptr || m_Points == nullptr)
		return 0;
	// The scoreboard shows the long lived beans of the player, not the running
	// result of this table: the table score is the same value while the player
	// sits, and only this one survives the visit.
	return doudizhu::ClampPointsForDisplay(m_Points->Score(pPlayer->GetCid()));
}

bool CGameControllerDouDizhu::SnapPlayer(int SnappingClient, CPlayer *pPlayer) const
{
	(void)SnappingClient;
	(void)pPlayer;
	// Every real player keeps the stock player object in every snapshot so the
	// scoreboard lists all connected players, including those still answering
	// the card code. Projected objects use TEAM_BLUE and stay out of both the
	// player list and the spectator list.
	return true;
}

bool CGameControllerDouDizhu::SnapCharacter(int SnappingClient, CCharacter *pCharacter) const
{
	if(pCharacter == nullptr || pCharacter->GetPlayer() == nullptr)
		return false;
	const int CharClientId = pCharacter->GetPlayer()->GetCid();
	if(!Server()->ClientIngame(CharClientId))
		return false;
	if(SnappingClient < 0)
		return true;
	if(Server()->IsSixup(SnappingClient))
		return true;
	if(CharClientId == SnappingClient)
		return true;
	return IsVisibleRoomPeer(SnappingClient, CharClientId);
}

// A client counts as a peer of the walkable room Flow when it really stands in
// that room. The rejected clients are covered here as well: a 0.7 client and an
// old client without 128 player support are put on the spectator team and keep
// their default LOBBY flow, so the team check is what keeps them out of a room's
// peer list even though their flow field still reads LOBBY.
bool CGameControllerDouDizhu::IsWalkableRoomClient(int ClientId, EClientFlow Flow) const
{
	if(Flow != EClientFlow::RESOURCE && Flow != EClientFlow::LOBBY)
		return false;
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId];
	if(pPlayer == nullptr)
		return false;
	if(!Server()->ClientIngame(ClientId))
		return false;
	if(Server()->IsSixup(ClientId))
		return false;
	if(!Server()->ClientSupportsServerMaxClients(ClientId))
		return false;
	if(pPlayer->GetTeam() == TEAM_SPECTATORS)
		return false;
	return m_aFlow[ClientId] == Flow;
}

// The peers of one room are its lowest eligible client ids, so the visible
// character set is the same for every viewer of that room and the last arrival
// is the one that stays hidden when the budget is spent. SnapCharacter forwards
// exactly those peers' real characters, so the same rule keeps every viewer's
// walkable room coherent.
bool CGameControllerDouDizhu::IsVisibleRoomPeer(int ViewerClientId, int OtherClientId) const
{
	if(ViewerClientId < 0 || ViewerClientId >= MAX_CLIENTS)
		return false;
	if(OtherClientId < 0 || OtherClientId >= MAX_CLIENTS || OtherClientId == ViewerClientId)
		return false;
	const EClientFlow Flow = m_aFlow[ViewerClientId];
	if(!IsWalkableRoomClient(ViewerClientId, Flow))
		return false;
	bool aEligible[MAX_CLIENTS] = {};
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
		aEligible[Client] = IsWalkableRoomClient(Client, Flow);
	const int MaxPeers = Flow == EClientFlow::RESOURCE ? doudizhu::MAX_RESOURCE_ROOM_PEERS :
																doudizhu::MAX_LOBBY_ROOM_PEERS;
	return doudizhu::IsRoomPeerVisible(aEligible, ViewerClientId, OtherClientId, MaxPeers);
}

void CGameControllerDouDizhu::ModifyCharacterSnapshot(int SnappingClient, CCharacter *pCharacter, CNetObj_Character *pStock, CNetObj_DDNetCharacter *pDDNet)
{
	(void)SnappingClient;
	// The hammer is the only visible weapon the client draws, and it covers the
	// card face the tee is standing on. Hide it in the fixed views; the two
	// walkable rooms keep the visible weapon of the local tee and its peers.
	int CharClientId = -1;
	if(pCharacter != nullptr && pCharacter->GetPlayer() != nullptr)
		CharClientId = pCharacter->GetPlayer()->GetCid();
	const bool WalkableRoom = CharClientId >= 0 && CharClientId < MAX_CLIENTS && FlowAllowsMovement(m_aFlow[CharClientId]);
	doudizhu::ApplyFixedViewWeaponSnapshot(WalkableRoom,
		pStock != nullptr ? &pStock->m_Weapon : nullptr,
		pStock != nullptr ? &pStock->m_AmmoCount : nullptr,
		pDDNet != nullptr ? &pDDNet->m_Flags : nullptr);

	if(pDDNet == nullptr)
		return;

	// The client draws its star trail from CHARACTERFLAG_INVINCIBLE. The
	// character keeps invincible logic enabled for freeze, damage and jump
	// protection; only the snapshot bit is limited to the current connection
	// that won the last settled hand. Projected objects never set this flag.
	if(CharClientId >= 0 && CharClientId < MAX_CLIENTS && pCharacter != nullptr &&
		pCharacter->Core()->m_Invincible && !HasVictoryTrail(CharClientId))
		pDDNet->m_Flags &= ~CHARACTERFLAG_INVINCIBLE;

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

doudizhu::ELanguage CGameControllerDouDizhu::LanguageFor(int ClientId) const
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return doudizhu::ELanguage::EN;
	// A manual choice wins. Without one the country is read live rather than from
	// the cached value: a client may send its start info again after a reconnect
	// or change it later, and the language is a preference, not a session fact.
	if(m_aLanguageOverride[ClientId])
		return m_aLanguage[ClientId];
	return doudizhu::LanguageForCountry(Server()->ClientCountry(ClientId));
}

void CGameControllerDouDizhu::SayLang(int ClientId, const char *pEnglish, const char *pChinese)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	GameServer()->SendChatTarget(ClientId, doudizhu::Text(LanguageFor(ClientId), pEnglish, pChinese));
}

// The confirmation is a system whisper rather than a server chat line, because
// the switch is a personal acknowledgement: the client shows private messages in
// a separate, easily noticed place. One path serves the entry language room and
// the vote menu, so
// the two cannot describe the same change differently.
void CGameControllerDouDizhu::SetLanguage(int ClientId, doudizhu::ELanguage Language)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(GameServer()->m_apPlayers[ClientId] == nullptr)
		return;
	m_aLanguage[ClientId] = Language;
	m_aLanguageOverride[ClientId] = true;
	if(Language == doudizhu::ELanguage::ZH)
		QueueSystemWhisper(ClientId, "Language set to Chinese.", "语言已切换为中文。");
	else
		QueueSystemWhisper(ClientId, "Language set to English.", "语言已切换为英文。");
	log_info("doudizhu", "language set; client_id=%d lang=%s", ClientId,
		Language == doudizhu::ELanguage::ZH ? "zh" : "en");
	// A player still in the entry language room (clicking a countryball, or
	// picking a language from the vote menu there) advances as soon as the
	// language is chosen.
	if(!m_aLanguageChosen[ClientId] && m_aFlow[ClientId] == EClientFlow::LANGUAGE)
		CompleteLanguageSelection(ClientId);
}

void CGameControllerDouDizhu::SendLanguageBroadcast(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId];
	if(pPlayer == nullptr || !Server()->ClientIngame(ClientId) || pPlayer->GetTeam() == TEAM_SPECTATORS)
		return;
	if(Server()->IsSixup(ClientId))
		return;
	if(!Server()->ClientSupportsServerMaxClients(ClientId))
		return;
	if(pPlayer->GetTeam() == TEAM_SPECTATORS)
		return;
	if(m_aFlow[ClientId] != EClientFlow::LANGUAGE)
		return;
	const int TickSpeed = Server()->TickSpeed();
	if(TickSpeed <= 0)
		return;
	const int Now = Server()->Tick();
	if(Now < m_aNextLanguageBroadcastTick[ClientId])
		return;
	// Refresh every 8 seconds so the 10 second client broadcast stays at full
	// opacity while the viewer is in the room.
	GameServer()->SendBroadcast(
		"请选择语言：点击左侧「中文」或右侧「English」\nSelect Language: Click left (中文) or right (English)", ClientId, true);
	m_aNextLanguageBroadcastTick[ClientId] = Now + 8 * TickSpeed;
}

void CGameControllerDouDizhu::CompleteLanguageSelection(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(GameServer()->m_apPlayers[ClientId] == nullptr)
		return;
	m_aLanguageChosen[ClientId] = true;
	if(!Config()->m_SvDdzResourceRoom)
	{
		// Without the room there is nothing to load, so the client goes straight to
		// the lobby. It takes a seat only when the table is still open; otherwise it
		// stays in the lobby with the SPECTATE button, which is the one view that
		// works without a seat.
		m_ResourceRoom.ForceReady(ClientId);
		SetFlow(ClientId, EClientFlow::LOBBY);
		PlaceCharacter(ClientId);
		SayBeansIntro(ClientId);
		TryJoinTable(ClientId);
		return;
	}
	m_ResourceRoom.ResetSkinReminder(ClientId);
	SetFlow(ClientId, EClientFlow::RESOURCE);
	PlaceCharacter(ClientId);
	SayLang(ClientId, "doudizhu: click LOAD to fetch every table resource, then VERIFY to answer the card code.",
		"斗地主：点「加载」加载全部桌面资源，再点「验证」回答验证码。");
	SayBeansIntro(ClientId);
	log_info("doudizhu", "resource room enter; client_id=%d", ClientId);
}

bool CGameControllerDouDizhu::HasVictoryTrail(int ClientId) const
{
	return doudizhu::IsVictoryTrailEligible(m_aVictoryTrailEligible, MAX_CLIENTS, ClientId);
}

void CGameControllerDouDizhu::ClearVictoryTrail(int ClientId)
{
	doudizhu::ClearVictoryTrailEligibility(m_aVictoryTrailEligible, MAX_CLIENTS, ClientId);
}

void CGameControllerDouDizhu::ClearVictoryTrails()
{
	doudizhu::ResetVictoryTrailEligibility(m_aVictoryTrailEligible, MAX_CLIENTS);
}

void CGameControllerDouDizhu::AwardVictoryTrails()
{
	int aSeatClients[MAX_SEATS];
	bool aSeatBots[MAX_SEATS];
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		const bool InTable = Seat < m_Session.SeatCount();
		const int ClientId = InTable ? m_Session.ClientInSeat(Seat) : -1;
		const bool Bot = !InTable || m_Session.IsBot(Seat);
		// Only a client that held the winning seat for this hand and is still
		// connected may earn the trail. A handed off seat has no client left, and
		// a reused client id must not inherit an older winner.
		const bool HumanConnected = ClientId >= 0 && ClientId < MAX_CLIENTS && !Bot &&
			GameServer()->m_apPlayers[ClientId] != nullptr && m_aSeatOwnerClient[Seat] == ClientId;
		aSeatClients[Seat] = HumanConnected ? ClientId : -1;
		aSeatBots[Seat] = !HumanConnected;
	}
	doudizhu::ReplaceVictoryTrailEligibility(m_aVictoryTrailEligible, MAX_CLIENTS, m_Session.SettleResult(),
		m_Session.SeatCount(), aSeatClients, aSeatBots);
}

// Called on every tick and idempotent: the first call of a hand captures the
// owners and assigns the hand id, every later call of that hand does nothing. A
// hand is recognized by leaving the lobby, so a redeal inside the same hand keeps
// its id: the redeal is not a settled hand and pays nothing.
void CGameControllerDouDizhu::CaptureHandOwners()
{
	if(m_Session.State() == ESessionState::LOBBY || m_aHandId[0] != '\0')
		return;
	// A new hand retires the previous hand's winners: the trail belongs only
	// to the last single result, not to earlier winners.
	ClearVictoryTrails();
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		const int ClientId = Seat < m_Session.SeatCount() ? m_Session.ClientInSeat(Seat) : -1;
		if(ClientId >= 0 && !m_Session.IsBot(Seat))
		{
			str_copy(m_aSeatOwnerName[Seat], Server()->ClientName(ClientId), sizeof(m_aSeatOwnerName[Seat]));
			m_aSeatOwnerClient[Seat] = ClientId;
		}
		else
		{
			m_aSeatOwnerName[Seat][0] = '\0';
			m_aSeatOwnerClient[Seat] = -1;
		}
	}
	// 16 random bytes as lower case hex. The id has to be unique across servers
	// that share one database, so a counter or the hand index of the session is
	// not enough.
	unsigned char aRandom[16];
	secure_random_fill(aRandom, sizeof(aRandom));
	static const char s_aHex[] = "0123456789abcdef";
	for(int Index = 0; Index < 16; Index++)
	{
		m_aHandId[Index * 2] = s_aHex[aRandom[Index] >> 4];
		m_aHandId[Index * 2 + 1] = s_aHex[aRandom[Index] & 0x0f];
	}
	m_aHandId[32] = '\0';
	m_aSubmittedHandId[0] = '\0';
	m_HandSettled = false;
	m_HandSettle = doudizhu::CSettleResult{};
	ClearVictoryTrails();
	log_info("doudizhu", "hand identified; hand=%s", m_aHandId);
}

// Queues the settlement of the hand exactly once. The write queue owns the retry,
// so a failed database write is retried there and this only has to avoid
// enqueueing the same hand twice. A settlement that could not be enqueued at all
// (queue full) is retried on the next tick.
void CGameControllerDouDizhu::FlushPointsSettlement()
{
	if(!m_HandSettled && m_Session.SettleResult().m_Valid && m_aHandId[0] != '\0')
	{
		// The session holds the deltas only until the next hand is dealt, so they
		// are copied here. After this the submission below does not depend on
		// which phase the session is in.
		m_HandSettle = m_Session.SettleResult();
		m_HandSettled = true;
		// Award from the settlement snapshot itself, independent of the
		// database write queue below.
		AwardVictoryTrails();
	}
	if(!m_HandSettled || m_aHandId[0] == '\0' || str_comp(m_aSubmittedHandId, m_aHandId) == 0)
		return;
	const doudizhu::CSettleResult &Settle = m_HandSettle;

	doudizhu::CPointsSettlement Settlement;
	str_copy(Settlement.m_aHandId, m_aHandId, sizeof(Settlement.m_aHandId));
	for(int Seat = 0; Seat < m_Session.SeatCount() && Seat < MAX_SEATS; Seat++)
	{
		if(m_aSeatOwnerName[Seat][0] == '\0')
			continue;
		doudizhu::CPointsSettlementEntry &Entry = Settlement.m_aEntries[Settlement.m_Count];
		str_copy(Entry.m_aName, m_aSeatOwnerName[Seat], sizeof(Entry.m_aName));
		Entry.m_Delta = Settle.m_aDelta[Seat];
		Settlement.m_Count++;
	}
	if(Settlement.m_Count == 0)
	{
		// A table of server driven seats only: nothing to store, and the hand must
		// still be marked so a later lobby does not try again.
		str_copy(m_aSubmittedHandId, m_aHandId, sizeof(m_aSubmittedHandId));
		return;
	}
	if(m_Points == nullptr)
		return;
	if(!m_Points->SubmitSettlement(Settlement, Server()->Tick()))
	{
		log_error("doudizhu", "points settlement not queued; hand=%s", m_aHandId);
		return;
	}
	str_copy(m_aSubmittedHandId, m_aHandId, sizeof(m_aSubmittedHandId));
	log_info("doudizhu", "points settlement queued; hand=%s entries=%d", m_aHandId, Settlement.m_Count);

	// The delta is announced as the change of this hand, not as the stored total:
	// the database may still fail, in which case the retained backup is what an
	// operator has to look at.
	for(int Index = 0; Index < Settlement.m_Count; Index++)
	{
		const doudizhu::CPointsSettlementEntry &Entry = Settlement.m_aEntries[Index];
		if(Entry.m_Delta == 0)
			continue;
		int ClientId = -1;
		for(int Seat = 0; Seat < m_Session.SeatCount() && Seat < MAX_SEATS; Seat++)
		{
			if(str_comp(m_aSeatOwnerName[Seat], Entry.m_aName) == 0 && m_aSeatOwnerClient[Seat] >= 0)
			{
				ClientId = m_aSeatOwnerClient[Seat];
				break;
			}
		}
		if(ClientId < 0 || GameServer()->m_apPlayers[ClientId] == nullptr)
			continue;
		// A client id can be reused after a reconnect; the delta belongs to the
		// name, so it is only announced to the connection that still carries it.
		if(str_comp(Server()->ClientName(ClientId), Entry.m_aName) != 0)
			continue;
		SendPointsDelta(ClientId, Entry.m_Delta);
	}
}

void CGameControllerDouDizhu::SayBeansIntro(int ClientId)
{
	// Negative beans are legal: the total is a running score, not a balance that
	// gates a seat. Saying it once keeps a player from assuming they were locked
	// out after a bad run.
	SayLang(ClientId,
		"doudizhu: /points shows your beans and rank. Negative beans are allowed and never block joining or playing.",
		"斗地主：/points 查询欢乐豆与排名。负分也可以继续游玩，不阻止入座，并会继续扣减。");
}

void CGameControllerDouDizhu::SendPointsDelta(int ClientId, int Delta)
{
	if(Delta == 0)
		return;
	char aEnglish[128];
	char aChinese[128];
	if(Delta > 0)
	{
		str_format(aEnglish, sizeof(aEnglish), "You gained %d beans", Delta);
		str_format(aChinese, sizeof(aChinese), "你获得了 %d 欢乐豆", Delta);
	}
	else
	{
		// A negative delta reads as "lost" rather than as "gained -20".
		str_format(aEnglish, sizeof(aEnglish), "You lost %lld beans", -static_cast<long long>(Delta));
		str_format(aChinese, sizeof(aChinese), "你失去了 %lld 欢乐豆", -static_cast<long long>(Delta));
	}
	QueueSystemWhisper(ClientId, aEnglish, aChinese);
}

bool CGameControllerDouDizhu::HandleChatCommand(int ClientId, const char *pText)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS || pText == nullptr)
		return false;
	doudizhu::EPointsQueryKind Kind = doudizhu::EPointsQueryKind::POINTS;
	char aTargetName[MAX_NAME_LENGTH];
	bool TooLong = false;
	// Only `points` / `rank` alone or with an argument belong to this game type.
	// `/pointsfoo`, `/pointslist`, `/rankteam`, and similar fall through to stock.
	if(!doudizhu::ParsePointsChatCommand(pText, &Kind, aTargetName, sizeof(aTargetName), &TooLong))
		return false;
	if(TooLong)
	{
		SayLang(ClientId, "Player name is too long.", "玩家名称过长。");
		return true;
	}
	if(m_Points == nullptr || !m_Points->Query(ClientId, Server()->Tick(), Kind, aTargetName))
	{
		if(Kind == doudizhu::EPointsQueryKind::RANK)
			SayLang(ClientId, "/rank is cooling down or unavailable, try again shortly.",
				"/rank 正在冷却或暂不可用，请稍后再试。");
		else
			SayLang(ClientId, "/points is cooling down or unavailable, try again shortly.",
				"/points 正在冷却或暂不可用，请稍后再试。");
	}
	return true;
}

// Menu entries of the default configuration. The command stored with an entry is
// the token, never the description, so the menu can be translated without
// changing what it does. A token that this game type does not know falls back to
// the stock vote path, including its rate limit.
bool CGameControllerDouDizhu::HandleVoteOption(int ClientId, const char *pCommand)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS || pCommand == nullptr)
		return false;
	// The hook runs before the stock path validates the caller, so a client id
	// without a player object has to be rejected here.
	if(GameServer()->m_apPlayers[ClientId] == nullptr)
		return false;
	if(str_comp_nocase(pCommand, "ddz_lang_zh") == 0)
	{
		SetLanguage(ClientId, doudizhu::ELanguage::ZH);
		return true;
	}
	if(str_comp_nocase(pCommand, "ddz_lang_en") == 0)
	{
		SetLanguage(ClientId, doudizhu::ELanguage::EN);
		return true;
	}
	if(str_comp_nocase(pCommand, "ddz_reset") == 0)
	{
		ResetClientFlow(ClientId);
		return true;
	}
	if(str_comp_nocase(pCommand, "ddz_delegate") == 0)
	{
		ToggleSeatDelegate(ClientId);
		return true;
	}
	return false;
}

const char *CGameControllerDouDizhu::MotdForClient(int ClientId) const
{
	if(ClientId >= 0 && ClientId < MAX_CLIENTS && str_comp(g_Config.m_SvMotd, DEFAULT_MOTD_BILINGUAL) == 0)
		return BuildJoinText(LanguageFor(ClientId), true);
	return g_Config.m_SvMotd;
}

const char *CGameControllerDouDizhu::WelcomeForClient(int ClientId) const
{
	if(ClientId >= 0 && ClientId < MAX_CLIENTS && str_comp(g_Config.m_SvWelcome, DEFAULT_WELCOME_BILINGUAL) == 0)
		return BuildJoinText(LanguageFor(ClientId), false);
	return g_Config.m_SvWelcome;
}

void CGameControllerDouDizhu::ModifyClientInfoSnapshot(int SnappingClient, CPlayer *pPlayer, CNetObj_ClientInfo *pInfo)
{
	if(pInfo == nullptr || pPlayer == nullptr)
		return;
	// Only the viewer's own body is replaced. Every other player keeps the skin
	// its identity carries, and the listed watchers are built from their own
	// `TeeInfos` in the projection, so they never pass through this hook.
	if(SnappingClient < 0 || SnappingClient >= MAX_CLIENTS || SnappingClient != pPlayer->GetCid())
		return;
	if(m_aFlow[SnappingClient] != EClientFlow::SPECTATOR)
		return;
	// The body would stand on the cards and the table centre while watching. The
	// skin name alone is replaced: `ddz1_transparent` is a fully transparent
	// atlas, so the custom colour and every other field stay as the player set
	// them, and `TeeInfos` itself is never written.
	StrToInts(pInfo->m_aSkin, std::size(pInfo->m_aSkin),
		doudizhu::LocalProjectionSkin(true, pPlayer->TeeInfos().m_aSkinName));
}

void CGameControllerDouDizhu::UpdateProjectionInput(int ViewerSeat)
{
	// Every rebuild starts from the table view. The resource, lobby and spectator
	// flags belong to the non table views, which build their input separately, so a
	// stale flag can never survive a seat change.
	m_ProjectionInput.m_SeatCount = m_Session.SeatCount();
	doudizhu::ResetProjectionViewFlags(m_ProjectionInput);
	m_ProjectionInput.m_ActingSeat = m_Session.ActingSeat();
	m_ProjectionInput.m_pLastPlayCards = &m_Session.LastPlay().m_Cards;
	m_ProjectionInput.m_LastPlaySeat = m_Session.LastPlaySeat();
	m_ProjectionInput.m_LastPlayTick = m_Session.LastPlayTick();
	m_ProjectionInput.m_SessionTick = m_Session.TickCount();
	m_ProjectionInput.m_StateStartTick = m_Session.StateStartTick();
	// The bottom cards are handed to the projection as an opaque list: it reads
	// the values only once LandlordSeat() >= 0, so a face down bottom card can
	// never reach a snapshot. The assigned tick times the reveal flight.
	m_ProjectionInput.m_pBottomCards = &m_Session.BottomCards();
	m_ProjectionInput.m_LandlordAssignedTick = m_Session.LandlordAssignedTick();
	m_ProjectionInput.m_BottomDeliveredTick = m_Session.BottomDeliveredTick();
	// Only a seat can leave the table it sits at; a spectator's LEAVE belongs to
	// the spectator view and is filled by UpdateSpectatorProjectionInput.
	m_ProjectionInput.m_TableLeaveEnabled = ViewerSeat >= 0;
	const bool Delegate = ViewerSeat >= 0 && ViewerSeat < MAX_SEATS && m_aSeatDelegate[ViewerSeat];
	m_ProjectionInput.m_DelegateButtonEnabled = ViewerSeat >= 0 && ViewerSeat < MAX_SEATS &&
		!m_Session.IsBot(ViewerSeat) && !m_Session.IsHandoff(ViewerSeat) && m_Session.ClientInSeat(ViewerSeat) >= 0;
	m_ProjectionInput.m_pDelegateButtonLabel = Delegate ? "Resume" : "Auto";
	m_ProjectionInput.m_pLookTargetSeat = m_aLookTargetSeat;
	m_ProjectionInput.m_pLookTarget = m_aLookTarget;
	m_ProjectionInput.m_pSelected = ViewerSeat >= 0 && ViewerSeat < MAX_SEATS ? m_aSelected[ViewerSeat] : nullptr;
	m_ProjectionInput.m_SelectedCount = ViewerSeat >= 0 && ViewerSeat < MAX_SEATS ? m_aSelectedCount[ViewerSeat] : 0;
	m_ProjectionInput.m_VisibleHandCards = VISIBLE_HAND_CARDS;
	m_ProjectionInput.m_ViewerActs = ViewerSeat >= 0 && !Delegate && m_Session.ActingSeat() == ViewerSeat;
	ClearSpectatorVisuals();
	// A player at the table sees who is watching, so the watcher row is filled for
	// a seated viewer as well. The bodies are display only and own no seat, so
	// nothing here can be pressed or read as a card.
	if(ViewerSeat >= 0)
		UpdateSpectatorVisuals();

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
		// projected object with a reserved slot: SnapCharacter suppresses the real
		// character and UpdateVisualIds reserves the real client id, so reusing it
		// here would replace that player's own client information with an avatar.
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
			// A hint is only offered when somebody else opened the round: a seat
			// that leads may play anything, so there is nothing to suggest. The
			// fourth slot is free in this phase, because BIDDING is over.
			if(!m_Session.IsRoundOpen())
			{
				m_ProjectionInput.m_aButtons[BUTTON_SLOT_3] = true;
				m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_3] = "Hint";
			}
		}
		break;
	default:
		break;
	}
	if(Delegate)
	{
		for(int Button = 0; Button < NUM_BUTTON_SLOTS; Button++)
		{
			m_ProjectionInput.m_aButtons[Button] = false;
			m_ProjectionInput.m_apButtonNames[Button] = nullptr;
		}
		m_ProjectionInput.m_pSelected = nullptr;
		m_ProjectionInput.m_SelectedCount = 0;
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
	const bool InRoom = Valid && Flow == EClientFlow::RESOURCE && Config()->m_SvDdzResourceRoom && m_ResourceRoom.InRoom(ClientId);
	m_ProjectionInput.m_SeatCount = m_Session.SeatCount();
	doudizhu::ResetProjectionViewFlags(m_ProjectionInput);
	m_ProjectionInput.m_ResourceRoomVisible = InRoom;
	m_ProjectionInput.m_LobbyVisible = Valid && Flow == EClientFlow::LOBBY;
	m_ProjectionInput.m_SpectatorView = Valid && Flow == EClientFlow::SPECTATOR;
	// The watcher list belongs to the spectator view alone; the lobby, the room
	// and the table clear it so a stale watcher can never be projected there.
	ClearSpectatorVisuals();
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
	m_ProjectionInput.m_pLookTarget = nullptr;
	m_ProjectionInput.m_pBottomCards = nullptr;
	m_ProjectionInput.m_LandlordAssignedTick = -1;
	m_ProjectionInput.m_BottomDeliveredTick = -1;
	m_ProjectionInput.m_TableLeaveEnabled = false;
	m_ProjectionInput.m_DelegateButtonEnabled = false;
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
		// The room's single action depends on its phase: LOAD starts the reveal,
		// and once the list has settled JOIN is the confirmation that enters the
		// lobby. During the reveal there is deliberately nothing to press.
		const doudizhu::EResourcePhase Phase = m_ResourceRoom.Phase(ClientId);
		if(Phase == doudizhu::EResourcePhase::PENDING)
		{
			m_ProjectionInput.m_aButtons[BUTTON_SLOT_1] = true;
			m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_1] = "Load";
		}
		else if(Phase == doudizhu::EResourcePhase::READY)
		{
			m_ProjectionInput.m_aButtons[BUTTON_SLOT_1] = true;
			m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_1] = "Verify";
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
			if(m_Session.IsHandoff(Seat))
				continue;
			m_ProjectionInput.m_aSeatToggleVisible[Seat] = true;
			m_ProjectionInput.m_aSeatBotChoices[Seat] = m_Session.IsBot(Seat);
		}
	}
}

void CGameControllerDouDizhu::UpdateVerificationProjectionInput(int ClientId)
{
	// Start from the lobby input so every shared field is cleared the usual way
	// (resource reveal, watcher row, seat bound values, buttons), then replace the
	// view with the one the code room uses. That keeps a stale table or lobby
	// object from surviving in a verification snapshot.
	UpdateLobbyProjectionInput(-1, ClientId);
	m_ProjectionInput.m_ResourceRoomVisible = false;
	m_ProjectionInput.m_LobbyVisible = false;
	m_ProjectionInput.m_SpectatorView = false;
	m_ProjectionInput.m_VerificationVisible = true;
	m_ProjectionInput.m_pVerification = ClientId >= 0 && ClientId < MAX_CLIENTS ? &m_VerificationRoom.Challenge(ClientId) : nullptr;
	for(int Button = 0; Button < NUM_BUTTON_SLOTS; Button++)
	{
		m_ProjectionInput.m_aButtons[Button] = false;
		m_ProjectionInput.m_apButtonNames[Button] = nullptr;
	}
	m_ProjectionInput.m_aButtons[BUTTON_SLOT_1] = true;
	m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_1] = "Confirm";
}

void CGameControllerDouDizhu::UpdateLanguageProjectionInput(int ClientId)
{
	// Start from the lobby input so every shared field is cleared the usual way,
	// then replace the view with the entry language selection room. That keeps a
	// stale table, lobby, room or code card from surviving in a language snapshot.
	UpdateLobbyProjectionInput(-1, ClientId);
	m_ProjectionInput.m_LanguageRoomVisible = true;
	m_ProjectionInput.m_ResourceRoomVisible = false;
	m_ProjectionInput.m_LobbyVisible = false;
	m_ProjectionInput.m_SpectatorView = false;
	m_ProjectionInput.m_VerificationVisible = false;
	m_ProjectionInput.m_pVerification = nullptr;
	for(int Button = 0; Button < NUM_BUTTON_SLOTS; Button++)
	{
		m_ProjectionInput.m_aButtons[Button] = false;
		m_ProjectionInput.m_apButtonNames[Button] = nullptr;
	}
}

// Fills the projection input for a spectator: the public table, every seat as a
// card back fan, the public play of the current round and the LEAVE button.
void CGameControllerDouDizhu::ClearSpectatorVisuals()
{
	// Every view starts from an empty list. A client that leaves the spectator
	// view, joins a seat or enters the resource room must not keep the watchers of
	// the previous frame in the shared input struct.
	m_ProjectionInput.m_SpectatorCount = 0;
	for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
		m_ProjectionInput.m_aSpectators[Index] = doudizhu::CSpectatorVisual{};
}

void CGameControllerDouDizhu::UpdateSpectatorVisuals()
{
	ClearSpectatorVisuals();
	// The list is the same for every viewer: real client ids in ascending order,
	// the lowest five of them. Ordering by the viewer would make two watchers
	// disagree about who occupies which side position, and a watcher that is
	// itself sixth would see a different set from a watcher who is first.
	int aWatchers[MAX_CLIENTS];
	int WatcherCount = 0;
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		CPlayer *pPlayer = GameServer()->m_apPlayers[Client];
		if(pPlayer == nullptr || !Server()->ClientIngame(Client) || pPlayer->GetTeam() == TEAM_SPECTATORS)
			continue;
		if(m_aFlow[Client] != EClientFlow::SPECTATOR)
			continue;
		aWatchers[WatcherCount++] = Client;
	}
	m_ProjectionInput.m_SpectatorCount = WatcherCount;

	const int Listed = std::min(WatcherCount, CVisualId::SPECTATORS_SHOWN);
	for(int Index = 0; Index < Listed; Index++)
	{
		const int Client = aWatchers[Index];
		CPlayer *pPlayer = GameServer()->m_apPlayers[Client];
		doudizhu::CSpectatorVisual &Visual = m_ProjectionInput.m_aSpectators[Index];
		Visual = doudizhu::CSpectatorVisual{};
		Visual.m_ClientId = Client;

		doudizhu::CVisualIdentity &Identity = Visual.m_Identity;
		Identity.m_Valid = true;
		str_copy(Identity.m_aName, Server()->ClientName(Client), sizeof(Identity.m_aName));
		str_copy(Identity.m_aClan, Server()->ClientClan(Client), sizeof(Identity.m_aClan));
		Identity.m_Country = Server()->ClientCountry(Client);
		const CTeeInfo &Tee = pPlayer->TeeInfos();
		str_copy(Identity.m_aSkin, Tee.m_aSkinName[0] != '\0' ? Tee.m_aSkinName : "default", sizeof(Identity.m_aSkin));
		Identity.m_UseCustomColor = Tee.m_UseCustomColor ? 1 : 0;
		Identity.m_ColorBody = Tee.m_ColorBody;
		Identity.m_ColorFeet = Tee.m_ColorFeet;

		// A watcher is a person in this list, so it shows the long lived beans of
		// that person. The position is not a score and is not used for it.
		Visual.m_Points = m_Points != nullptr ? m_Points->Score(Client) : 0;

		// The pose comes from the raw input the client already sent, which is
		// cached before the table neutralises it. Only the direction is taken from
		// the movement key; the aim target keeps its own vector because the eyes of
		// the projected tee follow it and the client derives it from the same
		// fields.
		const CNetObj_PlayerInput &Input = m_aLastInput[Client];
		const vec2 Target(static_cast<float>(Input.m_TargetX), static_cast<float>(Input.m_TargetY));
		const float TargetLength = length(Target);
		if(TargetLength > 0.001f)
		{
			Visual.m_TargetX = Target.x / TargetLength;
			Visual.m_TargetY = Target.y / TargetLength;
			// Continuous table-relative aim point (camera transform, can sit
			// between seats or outside the table) used for triangle interpolation.
			vec2 LookPoint = pPlayer->m_CameraInfo.ConvertTargetToWorld(vec2(0.0f, 0.0f), Target);
			const float LookLength = length(LookPoint);
			if(LookLength > 4096.0f)
				LookPoint = LookPoint * (4096.0f / LookLength);
			Visual.m_HasLookPoint = true;
			Visual.m_LookX = LookPoint.x;
			Visual.m_LookY = LookPoint.y;
		}
		// Which seat the watcher is watching is decided once, from its own cursor.
		// Every viewer then rebuilds the direction from its own geometry, so the
		// same watcher reads as facing the same seat on all four screens.
		Visual.m_LookSeat = doudizhu::ResolveSpectatorLookSeat(Visual.m_TargetX, Visual.m_TargetY, m_Session.SeatCount());
		Visual.m_Direction = std::clamp(Input.m_Direction, -1, 1);

		// A jump reads as a short window from the last rising edge, not as a level
		// of the key. The edge is recorded where the raw input arrives, which is
		// also the only place that sees a packet the table neutralises afterwards.
		constexpr int JUMP_WINDOW_TICKS = 12;
		if(m_aSpectatorJumpTick[Client] > 0 && Server()->Tick() - m_aSpectatorJumpTick[Client] < JUMP_WINDOW_TICKS)
			Visual.m_Jumped = 3;

		CCharacter *pCharacter = pPlayer->GetCharacter();
		if(pCharacter != nullptr)
		{
			// The eye emote is the one the real character would be snapped with, so
			// a /emote and a HAPPY/PAIN reaction of a watcher are visible on its
			// projected tee as well. The weapon and attack tick are never copied:
			// a watcher coming from the lobby still holds a hammer or gun on its
			// real character, and the projected arc avatar must not draw them.
			Visual.m_Emote = pCharacter->DetermineEyeEmote();
		}
		// A watcher avatar is display only and never carries a weapon or attack
		// animation, regardless of what its real character has equipped.
		Visual.m_Weapon = -1;
		Visual.m_AttackTick = 0;
		if(Visual.m_Emote == 0)
			Visual.m_Emote = EMOTE_NORMAL;
	}

	// The visual ids those rows are snapped as are captured per viewer in Snap
	// from the built projection (CaptureEmoticonRoutes), so nothing is cached
	// here: this helper is called during hit testing as well.
}

// Fills the projection input for a spectator: the public table, every seat as a
// card back fan, the public play of the current round and the LEAVE button.
void CGameControllerDouDizhu::UpdateSpectatorProjectionInput(int ClientId)
{
	UpdateLobbyProjectionInput(-1, ClientId);
	m_ProjectionInput.m_LanguageRoomVisible = false;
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
	// The bottom cards are public information once the landlord is known, so the
	// spectator gets the same list and the same reveal window as a seated
	// viewer. The projection is what refuses to read them earlier.
	m_ProjectionInput.m_pBottomCards = &m_Session.BottomCards();
	m_ProjectionInput.m_LandlordAssignedTick = m_Session.LandlordAssignedTick();
	m_ProjectionInput.m_BottomDeliveredTick = m_Session.BottomDeliveredTick();
	m_ProjectionInput.m_TableLeaveEnabled = false;
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_ProjectionInput.m_aFreezeStart[Seat] = m_aFreezeStart[Seat];
		m_ProjectionInput.m_aFreezeEnd[Seat] = m_aFreezeEnd[Seat];
	}
	for(int Seat = 0; Seat < SeatCount; Seat++)
		m_ProjectionInput.m_aAvatarId[Seat] = m_aVisualId[CVisualId::Avatar(Seat)];
	// A spectator also projects the seated players at the table, so it reads
	// their continuous aim points and seats the same way a seated viewer does.
	m_ProjectionInput.m_pLookTarget = m_aLookTarget;
	m_ProjectionInput.m_pLookTargetSeat = m_aLookTargetSeat;

	for(int Button = 0; Button < NUM_BUTTON_SLOTS; Button++)
	{
		m_ProjectionInput.m_aButtons[Button] = false;
		m_ProjectionInput.m_apButtonNames[Button] = nullptr;
	}
	m_ProjectionInput.m_aButtons[BUTTON_SLOT_1] = true;
	m_ProjectionInput.m_apButtonNames[BUTTON_SLOT_1] = "Leave";

	// The watchers themselves are the last objects of the view. The visual ids are
	// the ones this viewer's snapshot uses, so both the drawing and the emoticon
	// route read the same map.
	UpdateSpectatorVisuals();
}

// Thin dispatch: the lobby, resource and spectator views all press the same
// buttons through the same raw input path, so there is nothing to special case.
bool CGameControllerDouDizhu::HandleSpectatorInput(int ClientId, CNetObj_PlayerInput *pInput)
{
	return HandleLobbyInput(ClientId, pInput);
}

// Acceptance driver for the code room. It answers the code the room shows with the
// same three frames a client sends per press, so the two candidate hit tests, the
// selection toggle, CONFIRM and the submit all run through the real path.
//
// The plan is four candidate indices taken from the current challenge, rebuilt
// only at the start of a fresh press sequence: a challenge the room has already
// replaced is a new round, and re-reading it mid sequence would aim the remaining
// frames at cards that are no longer under the cursor. The lowest client id
// presses the first two candidates in the wrong order once, so the run records a
// rejected answer and the refreshed challenge before it answers correctly; every
// other client answers its first challenge directly.
void CGameControllerDouDizhu::DriveVerificationForTest(int ClientId)
{
	constexpr int STEP_COOLDOWN = 8;
	constexpr int STUCK_TICKS = 400;

	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(GameServer()->m_apPlayers[ClientId] == nullptr)
		return;
	// Anything but an open challenge means the driver has nothing to press. The
	// pacing is cleared with it, so a client that came back with a fresh
	// challenge is not held back by a phase of the previous view.
	if(m_aFlow[ClientId] != EClientFlow::VERIFICATION || !m_VerificationRoom.InRoom(ClientId))
	{
		m_aTestVerificationStep[ClientId] = 0;
		m_aTestLobbyCooldown[ClientId] = 0;
		return;
	}

	int &Cooldown = m_aTestLobbyCooldown[ClientId];
	// The code room has its own phase counter: the VERIFY press that opened this
	// room leaves the lobby driver's phase midway through its three frames, so
	// sharing it would fire a candidate click before any plan existed.
	int &Step = m_aTestVerificationStep[ClientId];
	if(Cooldown > 0)
	{
		Cooldown--;
		return;
	}

	const doudizhu::CVerificationChallenge &Challenge = m_VerificationRoom.Challenge(ClientId);
	const int Round = Challenge.m_Round;
	int &PickCount = m_aTestVerificationPickCount[ClientId];
	int &PlannedRound = m_aTestVerificationRound[ClientId];
	int &AnsweredRound = m_aTestVerificationAnswered[ClientId];
	// One wrong answer is enough to prove the gate: it is manufactured on the
	// lowest client id only, so the other clients reach the lobby on their first
	// challenge and the run stays short.
	const bool Wrong = ClientId == LowestClientId() && !m_aTestVerificationWrongDone[ClientId];

	if(Step == 0)
	{
		// A challenge whose CONFIRM was already sent is left alone until the room
		// replaces it. This is what makes a rejected answer observable rather than
		// re-submitted every eight ticks.
		if(AnsweredRound == Round)
		{
			if(Server()->Tick() - m_aTestVerificationLastTick[ClientId] > STUCK_TICKS)
			{
				log_info("doudizhu-test", "verification drive stuck; client_id=%d round=%d pick=%d tick=%d", ClientId,
					Round, PickCount, Server()->Tick());
				m_aTestVerificationLastTick[ClientId] = Server()->Tick();
			}
			Cooldown = STEP_COOLDOWN;
			return;
		}
		// The plan belongs to one challenge. Keeping it across the four clicks is
		// what lets the sequence accumulate; only a round the room has moved on
		// from is planned again.
		if(PlannedRound != Round)
		{
			int aPicks[doudizhu::VERIFICATION_CODE_LENGTH] = {};
			bool Resolved = true;
			for(int Slot = 0; Slot < doudizhu::VERIFICATION_CODE_LENGTH; Slot++)
			{
				aPicks[Slot] = -1;
				for(int Candidate = 0; Candidate < doudizhu::VERIFICATION_CANDIDATE_COUNT; Candidate++)
				{
					if(Challenge.m_aCandidates[Candidate] == Challenge.m_aCode[Slot])
					{
						aPicks[Slot] = Candidate;
						break;
					}
				}
				if(aPicks[Slot] < 0)
				{
					Resolved = false;
					break;
				}
			}
			if(!Resolved)
			{
				// The code is drawn from the candidates, so this cannot happen. It
				// is logged rather than forced, because a plan built from a broken
				// challenge would press arbitrary cards.
				log_info("doudizhu-test", "verification drive plan failed; client_id=%d round=%d", ClientId, Round);
				m_aTestVerificationLastTick[ClientId] = Server()->Tick();
				Cooldown = STEP_COOLDOWN;
				return;
			}
			if(Wrong)
			{
				// The code is free of duplicates, so swapping the first two
				// positions always names a different sequence while keeping the same
				// four cards: a wrong answer that is a wrong order, not a wrong set.
				const int Swap = aPicks[0];
				aPicks[0] = aPicks[1];
				aPicks[1] = Swap;
			}
			for(int Slot = 0; Slot < doudizhu::VERIFICATION_CODE_LENGTH; Slot++)
				m_aTestVerificationPicks[ClientId][Slot] = aPicks[Slot];
			PickCount = 0;
			PlannedRound = Round;
		}
		m_aTestVerificationLastTick[ClientId] = Server()->Tick();
	}
	float TargetX = 0.0f, TargetY = 0.0f;
	int Candidate = -1;
	if(PickCount < doudizhu::VERIFICATION_CODE_LENGTH)
	{
		Candidate = m_aTestVerificationPicks[ClientId][PickCount];
		// The resting offset is the right target for all three frames: the fire
		// frame happens before the card is selected, and the release frame does
		// not toggle anything, so the lift never moves the point being pressed.
		CLayout::VerificationCandidateOffset(Candidate, false, &TargetX, &TargetY);
	}
	else
	{
		// CONFIRM is view dependent, so the projection input is refreshed for this
		// viewer before the position is asked for. Building it is also what a
		// snapshot would do, so the click lands where the button is drawn.
		UpdateVisualIds(ClientId);
		UpdateVerificationProjectionInput(ClientId);
		ButtonPosition(m_ProjectionInput, 1, &TargetX, &TargetY);
	}

	// Same correction as the lobby driver: the packet carries a target relative
	// to the local character, and the server rebuilds the world point as
	// `character position + target`. In this room the character is pinned to the
	// region origin, so the term is zero, but it is written the same way so the
	// two drivers cannot diverge.
	vec2 CharacterOffset(0.0f, 0.0f);
	if(CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId])
	{
		if(const CCharacter *pCharacter = pPlayer->GetCharacter())
			CharacterOffset = pCharacter->Core()->m_Pos - ClientOrigin(ClientId);
	}
	TargetX -= CharacterOffset.x;
	TargetY -= CharacterOffset.y;

	CNetObj_PlayerInput Input = {};
	Input.m_TargetX = round_to_int(TargetX);
	Input.m_TargetY = round_to_int(TargetY);
	// The counter has to carry an explicit release, not just "whatever was last
	// known": SetFlow re-arms the click gate when the code room opens, and the
	// gate only reopens on a packet whose low bit is clear. Repeating the previous
	// value kept the gate closed for the whole first card, because the VERIFY press
	// that opened the room left the counter on an odd value. Clearing the low bit is
	// a single step (odd -> even), so `CountInput` reads exactly one release and no
	// press, which is what the gate expects between two clicks.
	const int PrevFire = m_aLastInput[ClientId].m_Fire;
	const int ReleasedFire = PrevFire & ~1;
	Input.m_Fire = Step == 1 ? ReleasedFire + 1 : ReleasedFire;
	HandleDirectInput(ClientId, &Input);

	// The bookkeeping of a submitted answer belongs to the frame that submitted
	// it, not to the end of the sequence: CONFIRM is followed by a release frame,
	// and by the time that frame runs the room may already carry the replacement
	// challenge of a rejected answer. Recording the round read before the press
	// keeps the new round unanswered, which is what lets the driver plan it.
	if(Step == 1 && Candidate < 0)
	{
		AnsweredRound = Round;
		if(Wrong)
		{
			// The rejection replaced the challenge. The flag stops this client from
			// manufacturing a second failure.
			m_aTestVerificationWrongDone[ClientId] = true;
			log_info("doudizhu-test", "verification wrong answer sent; client_id=%d round=%d tick=%d", ClientId, Round,
				Server()->Tick());
		}
	}

	log_info("doudizhu-test", "verification drive; client_id=%d round=%d step=%d action=%s index=%d plan_wrong=%d",
		ClientId, Round, Step, Candidate >= 0 ? "candidate" : "confirm", Candidate, Wrong ? 1 : 0);
	Step++;
	if(Step >= 3)
	{
		Step = 0;
		if(PickCount < doudizhu::VERIFICATION_CODE_LENGTH)
			PickCount++;
		// The answer changed the view, so the next dump is worth having.
		m_aTestProjectionLastTick[ClientId + 1] = -1000;
		m_aTestVerificationLastTick[ClientId] = Server()->Tick();
	}
	Cooldown = STEP_COOLDOWN;
}

// Acceptance driver for the views outside the table. It finds the one button the
// current view offers and presses it with the same three frames a client would
// send, so LOAD, VERIFY, JOIN, SPECTATE and LEAVE all go through the real hit test
// and dispatch. The code room is a sequence of clicks rather than a single button,
// so it hands over to DriveVerificationForTest and never selects a button here.
// The cooldown is separate from the in-table driver because this one runs while no
// seat is held.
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
	// The one shot handoff was already performed for this client, so it must not
	// walk back into the lobby flow and take a seat again: the seat it left is now
	// driven by the server and the run needs it to stay that way.
	if(m_aTestHandoffDone[ClientId])
		return;
	// The code room has its own sequence: four cards in the order the code names
	// them, then CONFIRM. Its own driver owns the pacing of that view.
	if(m_aFlow[ClientId] == EClientFlow::VERIFICATION)
	{
		DriveVerificationForTest(ClientId);
		return;
	}
	// A client that has just arrived in the lobby is left alone for a while: the
	// acceptance run needs a window in which the real client can walk around the
	// room before the synthetic press takes the seat. The window belongs to the
	// view, so a flow change restarts it (see SetFlow), and it is counted here
	// rather than in the cooldown so a frozen press phase cannot stretch it.
	if(m_aFlow[ClientId] == EClientFlow::LOBBY && m_aTestLobbySeen[ClientId] < LOBBY_ENTRY_WAIT_TICKS)
	{
		m_aTestLobbySeen[ClientId]++;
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

	// The entry language room has no button row: the driver aims directly at the
	// right-hand (English) countryball option through the same raw input path a
	// client uses, keeping existing English expectations intact.
	if(m_aFlow[ClientId] == EClientFlow::LANGUAGE)
	{
		float TargetX = 0.0f, TargetY = 0.0f;
		CLayout::LanguageOptionOffset(1, &TargetX, &TargetY);
		vec2 CharacterOffset(0.0f, 0.0f);
		if(CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId])
		{
			if(const CCharacter *pCharacter = pPlayer->GetCharacter())
				CharacterOffset = pCharacter->Core()->m_Pos - ClientOrigin(ClientId);
		}
		TargetX -= CharacterOffset.x;
		TargetY -= CharacterOffset.y;

		CNetObj_PlayerInput Input = {};
		Input.m_TargetX = round_to_int(TargetX);
		Input.m_TargetY = round_to_int(TargetY);
		const int PrevFire = m_aLastInput[ClientId].m_Fire;
		const int ReleasedFire = PrevFire & ~1;
		Input.m_Fire = Step == 1 ? ReleasedFire + 1 : ReleasedFire;
		HandleDirectInput(ClientId, &Input);

		log_info("doudizhu-test", "lobby input step=%d client_id=%d flow=%d action=LanguageEn button=1",
			Step, ClientId, static_cast<int>(EClientFlow::LANGUAGE));

		Step++;
		if(Step >= 3)
		{
			Step = 0;
			m_aTestProjectionLastTick[ClientId + 1] = -1000;
		}
		Cooldown = STEP_COOLDOWN;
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
	{
		// The room has three steps, and the driver takes them in order: LOAD
		// starts the reveal, VERIFY opens the card code room, and the JOIN that
		// follows only exists once the code was answered.
		const doudizhu::EResourcePhase Phase = m_ResourceRoom.Phase(ClientId);
		if(Phase == doudizhu::EResourcePhase::PENDING)
			pWanted = "Load";
		else if(Phase == doudizhu::EResourcePhase::READY)
			pWanted = "Verify";
	}
	else if(Flow == EClientFlow::LOBBY)
	{
		// The driver plays exactly one seat: the lowest client id that is still
		// connected. Every other client this switch drives is a probe, and a probe
		// is only useful in the spectator view, so it asks for SPECTATE rather
		// than competing for the single seat the player is meant to hold. Deciding
		// by client id instead of by seat occupancy keeps the two clients from
		// racing for the seat in the same tick. This is a boundary of the
		// acceptance driver, not of the game: a real second client picks JOIN
		// whenever a seat is free.
		const bool IsPlayer = ClientId == LowestClientId();
		pWanted = IsPlayer && CanJoinTable() ? "Join" : "Spectate";
	}
	else
	{
		// A probe stays in the spectator view. Pressing LEAVE would return it to
		// the lobby and immediately re-enter, and a view that is left and
		// re-entered says nothing new about the private information boundary the
		// probe exists to check. The player's own client never reaches this
		// branch: it holds a seat or is in the lobby.
		if(ClientId != LowestClientId())
			return;
		pWanted = "Leave";
	}

	int ButtonSlot = -1;
	for(int Slot = 0; pWanted != nullptr && Slot < NUM_BUTTON_SLOTS; Slot++)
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
	// The mapping is view dependent: the spectator LEAVE sits in the lower right
	// corner instead of the central button row, and the driver has to press the
	// point the projection would draw.
	ButtonPosition(m_ProjectionInput, ButtonSlot, &TargetX, &TargetY);

	// The button position is expressed in the viewer relative frame of the
	// projection. The packet field is not: the client aims from its own tee, and
	// the server rebuilds the world point as `character position + target`
	// (ViewerRelativeTarget). In the two walkable rooms the tee is not on the
	// region origin any more, so the raw offset has to be taken out here or the
	// press lands as far away from the button as the player walked. In the fixed
	// views the tee is pinned to the origin and the term is zero, which is why
	// the correction is written without a branch on the flow.
	vec2 CharacterOffset(0.0f, 0.0f);
	if(CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId])
	{
		if(const CCharacter *pCharacter = pPlayer->GetCharacter())
			CharacterOffset = pCharacter->Core()->m_Pos - ClientOrigin(ClientId);
	}
	TargetX -= CharacterOffset.x;
	TargetY -= CharacterOffset.y;

	CNetObj_PlayerInput Input = {};
	Input.m_TargetX = round_to_int(TargetX);
	Input.m_TargetY = round_to_int(TargetY);
	// The counter has to move like the client's does: advance by one to the next
	// odd value for the press, and leave it untouched for the release. Writing a
	// constant made the counter jump backwards when the real client's own packet
	// landed in between, and `CountInput` reads such a jump as a burst of presses
	// (1 -> 0 walks through seven odd values). Basing every frame on the last
	// known value keeps the transition a single edge whatever arrived meanwhile.
	const int PrevFire = m_aLastInput[ClientId].m_Fire;
	const int PressFire = (PrevFire & 1) != 0 ? PrevFire + 2 : PrevFire + 1;
	Input.m_Fire = Step == 1 ? PressFire : PrevFire;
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
	if(Flow == EClientFlow::LANGUAGE)
	{
		// The entry language room has two countryball options: left (Chinese) and
		// right (English). No button row or other target exists in this view.
		UpdateLanguageProjectionInput(ClientId);
		const int Option = HitTestLanguageOption(m_ProjectionInput, ViewerRelativeTarget.x, ViewerRelativeTarget.y);
		if(Config()->m_SvDdzTestInput)
			log_info("doudizhu-test", "language press; client_id=%d target=%.1f,%.1f option=%d", ClientId,
				ViewerRelativeTarget.x, ViewerRelativeTarget.y, Option);
		if(Option >= 0)
		{
			SetLanguage(ClientId, doudizhu::LanguageOptionValue(Option));
			PlayMapSound(ClientId, doudizhu::ESound::UI_CLICK);
			return true;
		}
		return false;
	}
	if(Flow == EClientFlow::VERIFICATION)
	{
		// The code room has exactly two kinds of target: CONFIRM and the eight
		// candidates. The button is tested first because it is the smaller object,
		// and the lobby/spectator branches below must not run here: JOIN,
		// SPECTATE and the AI switch do not exist in this view.
		UpdateVerificationProjectionInput(ClientId);
		const int Button = HitTestButton(m_ProjectionInput, ViewerRelativeTarget.x, ViewerRelativeTarget.y);
		if(Config()->m_SvDdzTestInput)
			log_info("doudizhu-test", "verification press; client_id=%d target=%.1f,%.1f button=%d", ClientId,
				ViewerRelativeTarget.x, ViewerRelativeTarget.y, Button);
		if(Button >= 0)
		{
			if(m_ProjectionInput.m_apButtonNames[Button] != nullptr &&
				str_comp(m_ProjectionInput.m_apButtonNames[Button], "Confirm") == 0)
				SubmitVerification(ClientId);
			return true;
		}
		const int Candidate = HitTestVerificationCandidate(m_ProjectionInput, ViewerRelativeTarget.x, ViewerRelativeTarget.y);
		if(Candidate < 0)
			return false;
		// The challenge records the picked digits, not a per candidate flag, so the
		// direction of the toggle is the difference of the selection count.
		const int PreviousSelected = m_VerificationRoom.Challenge(ClientId).m_SelectionCount;
		const bool Changed = m_VerificationRoom.Toggle(ClientId, Candidate);
		if(Changed)
		{
			const int Now = Server()->Tick();
			if(Now - m_aLastCardSelectSoundTick[ClientId] >= 2)
			{
				m_aLastCardSelectSoundTick[ClientId] = Now;
				const bool Selected = m_VerificationRoom.Challenge(ClientId).m_SelectionCount > PreviousSelected;
				PlayMapSound(ClientId, Selected ? doudizhu::ESound::CARD_SELECT : doudizhu::ESound::CARD_DESELECT);
			}
		}
		if(Config()->m_SvDdzTestInput)
			log_info("doudizhu-test", "verification select; client_id=%d candidate=%d changed=%d selected=%d", ClientId,
				Candidate, Changed ? 1 : 0, m_VerificationRoom.Challenge(ClientId).m_SelectionCount);
		return Changed;
	}

	if(Flow == EClientFlow::SPECTATOR)
		UpdateSpectatorProjectionInput(ClientId);
	else
		UpdateLobbyProjectionInput(-1, ClientId);

	// The AI switch of the thumbnail sits above a seat, away from the button row,
	// and is checked first so a press near an avatar never also presses a button.
	const int ToggledSeat = HitTestLobbyToggle(m_ProjectionInput, m_Session.SeatCount(), ViewerRelativeTarget.x, ViewerRelativeTarget.y);
	if(Config()->m_SvDdzTestInput)
		log_info("doudizhu-test", "room press; client_id=%d flow=%d target=%.1f,%.1f toggle=%d", ClientId,
			static_cast<int>(Flow), ViewerRelativeTarget.x, ViewerRelativeTarget.y, ToggledSeat);
	if(ToggledSeat >= 0)
	{
		ToggleSeatBot(-1, ToggledSeat);
		PlayMapSound(ClientId, doudizhu::ESound::UI_CLICK);
		return true;
	}

	const int Button = HitTestButton(m_ProjectionInput, ViewerRelativeTarget.x, ViewerRelativeTarget.y);
	if(Config()->m_SvDdzTestInput)
		log_info("doudizhu-test", "room press button=%d label=%s", Button,
			Button >= 0 && m_ProjectionInput.m_apButtonNames[Button] != nullptr ? m_ProjectionInput.m_apButtonNames[Button] : "none");
	if(Button < 0)
		return false;
	const char *pLabel = m_ProjectionInput.m_apButtonNames[Button];
	if(pLabel == nullptr)
		return false;
	if(str_comp(pLabel, "Load") == 0)
		StartResourceLoading(ClientId);
	else if(str_comp(pLabel, "Verify") == 0)
		StartVerification(ClientId);
	else if(str_comp(pLabel, "Join") == 0)
	{
		// JOIN means two different things depending on the view: it confirms the
		// resource room, and only the lobby's own JOIN takes a seat. Keeping them
		// apart is what keeps the code room from seating a player who never saw
		// the lobby table.
		log_info("doudizhu", "room button; client_id=%d flow=%d button=%s state=%s", ClientId, static_cast<int>(Flow),
			pLabel, SessionStateName(m_Session.State()));
		if(Flow == EClientFlow::RESOURCE)
			ConfirmLobbyEntry(ClientId);
		else
			TryJoinTable(ClientId);
	}
	else if(str_comp(pLabel, "Spectate") == 0)
		EnterSpectator(ClientId);
	else if(str_comp(pLabel, "Leave") == 0)
	{
		m_aSpectateReturn[ClientId] = doudizhu::ERegion::LOBBY;
		SetFlow(ClientId, EClientFlow::LOBBY);
		PlaceCharacter(ClientId);
		SayLang(ClientId, "doudizhu: back in the lobby.", "斗地主：已回到大厅。");
		PlayMapSound(ClientId, doudizhu::ESound::SEAT_LEAVE);
		log_info("doudizhu", "spectator leave; client_id=%d", ClientId);
	}
	else
		return false;
	return true;
}

// The resource room and the lobby have no selectable cards and no weapons, but
// they are places a player walks in: only the action fields are dropped there,
// so DDNet's own physics moves the tee. The spectator view is a fixed
// composition, so it loses movement and jump as well.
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

	const bool Walking = FlowAllowsMovement(m_aFlow[ClientId]);
	if(HasUiFocus(pInput->m_PlayerFlags))
	{
		EndDrag(ClientId);
		m_aFireHeld[ClientId] = false;
		ClearItemWheel(ClientId);
		if(!m_aUiFocusHeld[ClientId])
		{
			// Keep the gates armed for the whole UI session and do not feed the
			// raw focused packets to Observe(): a click or the Enter key used to
			// close chat must not leak out as a table click when focus returns.
			m_aInputClickGate[ClientId].RequireRelease();
			m_aInputHoldGate[ClientId].RequireRelease();
			m_aUiFocusHeld[ClientId] = true;
		}
		// A menu or the chat must not walk the tee either: the keys belong to the
		// interface while it has focus.
		ClearItemWheel(ClientId);
		RebaseRoomFireFilter(ClientId);
		// A jump that starts while the interface has focus is not a table action,
		// but it is still a visible move of the watcher behind the interface.
		if((m_aLastInput[ClientId].m_Jump & 1) == 0 && (pInput->m_Jump & 1) != 0)
			m_aSpectatorJumpTick[ClientId] = Server()->Tick();
		ClearMovementInput(pInput);
		pInput->m_Fire = m_aRoomFireFilter[ClientId].Value();
		m_aLastInput[ClientId] = *pInput;
		return true;
	}
	m_aUiFocusHeld[ClientId] = false;

	const CNetObj_PlayerInput Previous = m_aLastInput[ClientId];
	// Movement changes are rare, so only a change is logged. This is the packet
	// before any filtering, which is what tells a read of the log whether a key
	// reached the server at all, separately from whether the tee then moved.
	if(Config()->m_SvDdzTestProjectionDir[0] != '\0' &&
		(Previous.m_Direction != pInput->m_Direction || (Previous.m_Jump & 1) != (pInput->m_Jump & 1)))
	{
		log_info("doudizhu-test", "room input; client_id=%d flow=%d direction=%d jump=%d flags=%d walking=%d",
			ClientId, static_cast<int>(m_aFlow[ClientId]), pInput->m_Direction, pInput->m_Jump & 1,
			pInput->m_PlayerFlags, Walking ? 1 : 0);
	}
	// A held button that crosses a view change completes the old gesture instead of
	// pressing whatever sits under the cursor in the new view. Observe() records a
	// release, Pressed() drops everything until that release has arrived.
	m_aInputClickGate[ClientId].Observe(*pInput);
	m_aInputHoldGate[ClientId].Observe(*pInput);
	const bool FirePressed = m_aInputClickGate[ClientId].Pressed(Previous, *pInput);
	// The spectator projection copies the pose of a watcher, so the jump edge has
	// to be recorded here: the raw packet is the only frame that still carries it
	// before the table neutralises movement.
	if((Previous.m_Jump & 1) == 0 && (pInput->m_Jump & 1) != 0)
		m_aSpectatorJumpTick[ClientId] = Server()->Tick();
	// Only the frames that carry a press or a held button are logged: the client
	// also sends a released packet every tick, and those would bury the evidence.
	if(Config()->m_SvDdzTestInput && (FirePressed || pInput->m_Fire != 0))
		log_info("doudizhu-test", "lobby fire; client_id=%d pressed=%d prev_fire=%d cur_fire=%d prev_target=%d,%d cur_target=%d,%d",
			ClientId, FirePressed ? 1 : 0, Previous.m_Fire, pInput->m_Fire, Previous.m_TargetX, Previous.m_TargetY,
			pInput->m_TargetX, pInput->m_TargetY);
	// Cache the raw input before it is neutralised: the cursor position is read
	// from here, because the player object does not expose its last raw input.
	m_aLastInput[ClientId] = *pInput;

	bool ConsumedByUi = false;
	if(FirePressed)
	{
		const vec2 ViewerTarget = ViewerRelativeTarget(ClientId);
		ConsumedByUi = TryPressRoomButton(ClientId, ViewerTarget);
		if(!ConsumedByUi && m_aFlow[ClientId] == EClientFlow::SPECTATOR)
			ConsumedByUi = HandleItemWheelClick(ClientId, ViewerTarget, Server()->Tick());
	}

	EndDrag(ClientId);
	m_aFireHeld[ClientId] = false;
	const bool FireDown = (pInput->m_Fire & 1) != 0;
	if(Walking && FlowAllowsMovement(m_aFlow[ClientId]))
	{
		// Only a gameplay press confirmed by the click gate advances the output
		// counter. Raw CountInput against a neutralised cached packet would replay
		// the counter change made while the UI had focus as a hammer swing.
		m_aRoomFireFilter[ClientId].UpdatePress(FirePressed && !ConsumedByUi, FireDown);
		NeutralizeRoomInput(pInput);
		pInput->m_Fire = m_aRoomFireFilter[ClientId].Value();
	}
	else
	{
		RebaseRoomFireFilter(ClientId);
		ClearMovementInput(pInput);
		pInput->m_Fire = m_aRoomFireFilter[ClientId].Value();
	}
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
	// Players, spectators and the server author draw from one rotation: a slot
	// only ever carries one identity, so sharing the pool is what keeps the
	// identities from colliding, not a separate reserve.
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

// Queues one server written line for a single receiver. It is not chat between
// players: the client renders it as a received private message, whose author is
// the "system" identity. The identity is captured here in the language of the
// receiver and the line takes the next slot of the same rotation a player line
// uses, so SnapChatHeads projects it exactly like any other speaker.
bool CGameControllerDouDizhu::QueueSystemWhisper(int ClientId, const char *pEnglish, const char *pChinese)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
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
	{
		// Losing guidance is better than dropping a private line of a player or
		// reusing a slot whose identity a receiver is still about to see, so the
		// caller is told and the message is not queued at all.
		log_error("doudizhu", "system whisper queue full; client_id=%d", ClientId);
		return false;
	}

	CQueuedChat &Message = m_aQueuedChat[Entry];
	Message = CQueuedChat{};
	const doudizhu::ELanguage Language = LanguageFor(ClientId);
	Message.m_Active = true;
	Message.m_SystemMessage = true;
	Message.m_Sequence = m_QueuedChatSequence++;
	Message.m_SpeakerClientId = -1;
	Message.m_Team = TEAM_WHISPER_RECV;
	Message.m_VersionFlags = CGameContext::FLAG_SIX;
	Message.m_QueuedTick = Server()->Tick();
	Message.m_Slot = Message.m_Sequence % doudizhu::CVisualId::CHAT_HEADS;
	Message.m_Identity = doudizhu::SystemAuthorIdentity(Language);
	str_copy(Message.m_aText, doudizhu::Text(Language, pEnglish, pChinese), sizeof(Message.m_aText));
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		Message.m_aPending[Client] = Client == ClientId;
		Message.m_aSent[Client] = Client != ClientId;
	}
	if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
		log_info("doudizhu-test", "system chat queued; slot=%d seq=%d receiver=%d",
			Message.m_Slot, Message.m_Sequence, ClientId);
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

// Emoticons of a projected person. The stock message names one client id, so a
// receiver that renders the speaker under a reserved visual id needs the bubble
// under the id that object was snapped with: a seat avatar of the table or lobby
// view or a mirrored spectator avatar on the outer arc (including a spectator's
// own arc avatar, because their real tee is hidden behind a transparent skin at
// the table centre). A speaker in a walkable room keeps the stock path only for
// receivers that actually snap the speaker's real character; a player object
// alone draws no tee. A receiver that does not render the speaker drops the
// message, because its real id belongs to the speaker's scoreboard entry and no
// projected object may borrow it.
bool CGameControllerDouDizhu::RouteEmoticon(int ChatterClientId, int Emoticon, int TargetClientId)
{
	if(ChatterClientId < 0 || ChatterClientId >= MAX_CLIENTS)
		return false;
	if(TargetClientId < 0 || TargetClientId >= MAX_CLIENTS)
		return false;
	CPlayer *pTarget = GameServer()->m_apPlayers[TargetClientId];
	if(pTarget == nullptr)
		return false;
	CPlayer *pChatter = GameServer()->m_apPlayers[ChatterClientId];
	const bool SenderIsSpectator = m_aFlow[ChatterClientId] == EClientFlow::SPECTATOR;
	const bool SenderIsSeated = m_aFlow[ChatterClientId] == EClientFlow::SEATED;
	const bool ReceiverSeesSpectators = m_aFlow[TargetClientId] == EClientFlow::SPECTATOR || m_aFlow[TargetClientId] == EClientFlow::SEATED;
	const bool ReceiverSeesSeats = m_aFlow[TargetClientId] == EClientFlow::SPECTATOR || m_aFlow[TargetClientId] == EClientFlow::SEATED ||
		m_aFlow[TargetClientId] == EClientFlow::LOBBY;
	CCharacter *pChatterCharacter = pChatter != nullptr ? pChatter->GetCharacter() : nullptr;
	const bool ReceiverSnapsRealSender = pChatterCharacter != nullptr && SnapCharacter(TargetClientId, pChatterCharacter);
	const doudizhu::CEmoticonRouteResult Result = doudizhu::ResolveEmoticonRoute(ChatterClientId, SenderIsSpectator, SenderIsSeated,
		TargetClientId, ReceiverSeesSpectators, ReceiverSeesSeats, ReceiverSnapsRealSender, m_aEmoticonRoutes[TargetClientId]);
	if(Result.m_Action == doudizhu::EEmoticonRouteAction::STOCK)
		return false;
	if(Result.m_Action == doudizhu::EEmoticonRouteAction::PROJECTED)
	{
		// The id stands for the speaker in this receiver's snapshot, so the
		// bubble is drawn over the projected avatar.
		GameServer()->SendEmoticon(Result.m_VisualId, Emoticon, TargetClientId);
		if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
		{
			log_info("doudizhu-test", "emoticon routed; sender=%d receiver=%d visual_id=%d tick=%d",
				ChatterClientId, TargetClientId, Result.m_VisualId, Server()->Tick());
			// Force the next snapshot of this receiver to be dumped, so the
			// CSV holds the id the bubble was routed to.
			m_aTestProjectionLastTick[TargetClientId + 1] = -1000;
		}
		return true;
	}
	// Drop. A watcher beyond the five listed positions has no avatar of its own
	// and the overflow indicator stands for nobody, so that case is logged as an
	// overflow rather than a silent drop.
	if(Result.m_Overflow && Config()->m_SvDdzTestProjectionDir[0] != '\0')
		log_info("doudizhu-test", "emoticon hidden; sender=%d receiver=%d reason=overflow tick=%d",
			ChatterClientId, TargetClientId, Server()->Tick());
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
	// the tee preview need. TEAM_BLUE keeps the stand-in out of both the red
	// player section and the spectator section of the scoreboard.
	PlayerInfo.m_Team = TEAM_BLUE;
	PlayerInfo.m_Score = 0;
	PlayerInfo.m_Latency = 0;
	Server()->SnapNewItem(Id, PlayerInfo);
}

// Projects the stand-in of the oldest unfinished line of every slot for this
// viewer. The identity is re-sent on every snapshot while the message waits,
// because the client drops a name it no longer receives a player info for.
//
// Every view uses the same four slots: the projection of the table, the lobby,
// the verification room and the resource room leaves them free, so a line of a
// player, of a spectator or of the server author is projected the same way and
// the flow of the viewer does not matter here.
void CGameControllerDouDizhu::SnapChatHeads(int ViewerClientId, int ServerTick, bool *pUsedSnapIds)
{
	if(ViewerClientId < 0 || ViewerClientId >= MAX_CLIENTS)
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
		if(Id < 0 || Id >= MAX_CLIENTS || (pUsedSnapIds != nullptr && pUsedSnapIds[Id]))
			continue;
		if(pUsedSnapIds != nullptr)
			pUsedSnapIds[Id] = true;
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
//
// The queue is drained in sequence order, not in array order. Player lines and
// server authored lines share one rotation of slots, so two lines can become
// ready in the same tick; sending them by sequence keeps a multi line message,
// such as the three lines of the skin hint, in the order it was written.
void CGameControllerDouDizhu::FlushQueuedChat(int ServerTick)
{
	// A line that no receiver can be served for must not block its slot forever,
	// for example while the receiver is disconnected or has not rebuilt its id
	// map yet.
	constexpr int MAX_AGE_TICKS = 15 * 50;

	int aOrder[MAX_QUEUED_CHATS];
	int OrderCount = 0;
	for(int Index = 0; Index < MAX_QUEUED_CHATS; Index++)
	{
		if(m_aQueuedChat[Index].m_Active)
			aOrder[OrderCount++] = Index;
	}
	std::sort(aOrder, aOrder + OrderCount, [this](int Left, int Right) {
		return m_aQueuedChat[Left].m_Sequence < m_aQueuedChat[Right].m_Sequence;
	});

	for(int Position = 0; Position < OrderCount; Position++)
	{
		CQueuedChat &Message = m_aQueuedChat[aOrder[Position]];
		if(!Message.m_Active)
			continue;

		const bool Expired = ServerTick - Message.m_QueuedTick > MAX_AGE_TICKS;
		bool AnyPending = false;
		for(int Client = 0; Client < MAX_CLIENTS; Client++)
		{
			if(!Message.m_aPending[Client])
				continue;
			// Both kinds of line are dropped for the same reasons; only the reason
			// a live client still counts as unreachable differs. Guidance of this
			// game type has to reach the receiver even with DND or whispers turned
			// off, but it still needs a live 0.6 client that the projected author
			// id belongs to, while a player line keeps the stock receive filter.
			const bool Sixup = Message.m_SystemMessage && Server()->IsSixup(Client);
			const bool Dropping = Expired || GameServer()->m_apPlayers[Client] == nullptr || Sixup ||
				(!Message.m_SystemMessage && !ReceivesChat(Client, Message.m_Team, Message.m_VersionFlags));
			if(Dropping)
			{
				if(Message.m_SystemMessage)
				{
					log_warn("doudizhu", "system chat dropped; slot=%d seq=%d receiver=%d reason=%s",
						Message.m_Slot, Message.m_Sequence, Client,
						Expired ? "expired" : (GameServer()->m_apPlayers[Client] == nullptr ? "left" : "sixup"));
				}
				else if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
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
			// The slot may not carry a stand-in for this receiver yet: the id map
			// has not been rebuilt, or the line is newer than the identity that
			// the slot currently shows.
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
			Out.m_Team = Message.m_SystemMessage ? TEAM_WHISPER_RECV : (Message.m_Team == TEAM_ALL ? 0 : 1);
			Out.m_ClientId = Id;
			Out.m_pMessage = Message.m_aText;
			Server()->SendPackMsg(&Out, MSGFLAG_VITAL | MSGFLAG_NORECORD, Client);
			if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
			{
				if(Message.m_SystemMessage)
					log_info("doudizhu-test", "system chat delivered; slot=%d seq=%d author_id=%d receiver=%d",
						Message.m_Slot, Message.m_Sequence, Id, Client);
				else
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
	const doudizhu::ELanguage Language = LanguageFor(ClientId);
	const bool Chinese = Language == doudizhu::ELanguage::ZH;
	char aBuffer[256];

	if(ViewerSeat < 0)
	{
		str_format(aBuffer, sizeof(aBuffer), Chinese ? "斗地主：旁观中，状态 %s" : "doudizhu: spectating, state %s",
			Chinese ? SessionStateNameZh(m_Session.State()) : SessionStateName(m_Session.State()));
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
		Chinese ? "斗地主：%s 回合=%s %d.%02d秒 已选=%d 显示=%d/%d" :
					"doudizhu: %s turn=%s %d.%02ds selected=%d shown=%d/%d",
		Chinese ? SessionStateNameZh(m_Session.State()) : SessionStateName(m_Session.State()), aActing,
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
	// resource room that is x=1536, which the MAX_AIM_DISTANCE clamp then
	// collapses to a direction that has nothing to do with where the cursor is,
	// and every button in that room becomes unclickable. Passing the zero vector
	// keeps the camera transform (zoom, deadzone, follow factor) and drops the
	// region offset, which is exactly the viewer relative frame CLayout uses.
	// Note that CPlayer::CCameraInfo is a public member but its last input is
	// not, so the controller keeps its own copy of the raw input.
	const CNetObj_PlayerInput &Input = m_aLastInput[ClientId];
	// The camera is centred on the predicted local character, so the world point
	// under the cursor is the character position plus the camera transform of the
	// raw target. Subtracting the region origin turns that into the frame
	// CLayout is written in. In the fixed views the character stands on the
	// origin and the extra term is zero; in the resource room and the lobby the
	// player can walk, and without this term every button would drift away from
	// the cursor by exactly the distance walked.
	vec2 CharacterOffset(0.0f, 0.0f);
	if(const CCharacter *pCharacter = pPlayer->GetCharacter())
		CharacterOffset = pCharacter->Core()->m_Pos - ClientOrigin(ClientId);
	vec2 Target = CharacterOffset + pPlayer->m_CameraInfo.ConvertTargetToWorld(vec2(0.0f, 0.0f), vec2(Input.m_TargetX, Input.m_TargetY));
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
	// A drag toggles one card per tick; without the throttle a sweep across the
	// hand would fire a click for every card. The seat's client is the listener,
	// because a card can also be toggled through the confirm key path.
	{
		const int ClientId = m_Session.ClientInSeat(Seat);
		if(ClientId >= 0 && ClientId < MAX_CLIENTS)
		{
			const int Now = Server()->Tick();
			if(Now - m_aLastCardSelectSoundTick[ClientId] >= 2)
			{
				m_aLastCardSelectSoundTick[ClientId] = Now;
				PlayMapSound(ClientId, m_aSelected[Seat][Index] ? doudizhu::ESound::CARD_SELECT : doudizhu::ESound::CARD_DESELECT);
			}
		}
	}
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
	const doudizhu::ELanguage Language = LanguageFor(ClientId);
	char aBuffer[192];
	str_format(aBuffer, sizeof(aBuffer), "%s%s", doudizhu::Text(Language, "doudizhu: ", "斗地主："),
		doudizhu::LocalizeError(Language, pError));
	GameServer()->SendChatTarget(ClientId, aBuffer);
	// An error is exactly the moment a player needs to hear that the action did
	// not happen; the chat line alone is easy to miss mid hand.
	PlayMapSound(ClientId, doudizhu::ESound::UI_INVALID);
}

// One embedded map sound to one client. The sound set lives inside the map, so
// the message only names an index and the client resolves it through
// `CMapSounds`; nothing is downloaded and nothing is loaded per cue.
//
// The filters mirror the projection: a client that is not in game, a 0.7 client
// and an old client are all unable to load the map sounds or are not part of the
// table's composition, and a demo client (negative id) has no ears.
void CGameControllerDouDizhu::PlayMapSound(int ClientId, doudizhu::ESound Sound)
{
	if(!Config()->m_SvDdzSound)
		return;
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(GameServer()->m_apPlayers[ClientId] == nullptr)
		return;
	if(!Server()->ClientIngame(ClientId))
		return;
	if(Server()->IsSixup(ClientId))
		return;
	if(!Server()->ClientSupportsServerMaxClients(ClientId))
		return;
	const int Index = static_cast<int>(Sound);
	if(Index < 0 || Index >= doudizhu::NUM_SOUNDS)
		return;

	CNetMsg_Sv_MapSoundGlobal Msg;
	Msg.m_SoundId = Index;
	// Vital so a lost packet does not silently drop the cue, and not recorded so a
	// demo keeps the session's own timeline rather than one client's ears.
	Server()->SendPackMsg(&Msg, MSGFLAG_VITAL | MSGFLAG_NORECORD, ClientId);

	if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
		log_info("doudizhu-test", "map sound; client_id=%d sound=%d name=%s tick=%d", ClientId, Index,
			doudizhu::SoundName(Sound), Server()->Tick());
}

// A cue of the table itself goes to the people who can see the table: the three
// seats and every watcher. The walkable rooms are silent apart from their own
// background loop, so a card being played is not heard by somebody who is still
// loading skins in another room.
void CGameControllerDouDizhu::PlayTableSound(doudizhu::ESound Sound)
{
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		if(GameServer()->m_apPlayers[Client] == nullptr)
			continue;
		if(m_aFlow[Client] != EClientFlow::SEATED && m_aFlow[Client] != EClientFlow::SPECTATOR)
			continue;
		PlayMapSound(Client, Sound);
	}
}

// Turns the session's own progress into cues. It runs once per tick after the
// session moved, and it decides everything by comparing the session against the
// values it saw last time, so a cue fires exactly once per transition no matter
// which path (client click, bot, timeout) caused it.
void CGameControllerDouDizhu::UpdateSessionAudio()
{
	const int ServerTick = Server()->Tick();
	const doudizhu::ESessionState State = m_Session.State();
	const int HandIndex = m_Session.HandIndex();

	// A new hand starts the cursors over. The action count also guards against a
	// history that was cleared without a hand index change (a redeal), because a
	// shorter history can only mean the list was reset.
	if(HandIndex != m_AudioHandIndex || static_cast<int>(m_Session.ActionHistory().size()) < m_AudioActionCount)
	{
		m_AudioHandIndex = HandIndex;
		m_AudioActionCount = 0;
		m_AudioLandlordSeat = -1;
		m_AudioLastTimerSec = -1;
		m_AudioSettleCuePending = 0;
		m_AudioSettleCueTick = 0;
		m_AudioSettleCueSent = false;
	}

	// A dealt hand announces itself once. The dealing state is entered by the
	// session alone, so the state edge is enough.
	if(State == doudizhu::ESessionState::DEALING && m_AudioState != static_cast<int>(doudizhu::ESessionState::DEALING))
		PlayTableSound(doudizhu::ESound::DEAL_SHUFFLE);

	// Every action that was applied since the last pass gets its cue. The history
	// is the same list the bots read, so a bot's play sounds exactly like a
	// player's play, which is what makes a table with three AI seats readable.
	const std::vector<doudizhu::CActionRecord> &History = m_Session.ActionHistory();
	bool BombOrRocketThisTick = false;
	bool LandlordCueThisTick = false;
	for(int Index = m_AudioActionCount; Index < static_cast<int>(History.size()); Index++)
	{
		const doudizhu::CActionRecord &Record = History[Index];
		const int Cue = doudizhu::SoundForAction(Record);
		if(Cue < 0)
			continue;
		const doudizhu::ESound Sound = static_cast<doudizhu::ESound>(Cue);
		if(Sound == doudizhu::ESound::PLAY_BOMB || Sound == doudizhu::ESound::PLAY_ROCKET)
			BombOrRocketThisTick = true;
		if(Sound == doudizhu::ESound::ROB_LANDLORD)
			LandlordCueThisTick = true;
		PlayTableSound(Sound);
	}
	m_AudioActionCount = static_cast<int>(History.size());

	// The landlord is crowned by the end of the robbing phase. When the robbing
	// action itself was recorded in this tick its own cue already played, so the
	// extra strike is skipped; without a rob (nobody robbed) the crowning is still
	// worth a sound.
	const int LandlordSeat = m_Session.LandlordSeat();
	if(m_AudioLandlordSeat < 0 && LandlordSeat >= 0 && !LandlordCueThisTick)
		PlayTableSound(doudizhu::ESound::ROB_LANDLORD);
	m_AudioLandlordSeat = LandlordSeat;

	// The result of a hand is announced after the play that ended it has been
	// heard. A spring adds its own accent first, and a bomb or a rocket pushes the
	// fanfare back far enough not to be buried under the impact.
	const doudizhu::CSettleResult &Settle = m_Session.SettleResult();
	if(State == doudizhu::ESessionState::SETTLING && m_AudioState != static_cast<int>(doudizhu::ESessionState::SETTLING))
	{
		const bool Spring = Settle.m_Valid && (Settle.m_Spring || Settle.m_AntiSpring);
		if(Spring)
			PlayTableSound(doudizhu::ESound::SPRING_ACCENT);
		m_AudioSettleCuePending = 1;
		m_AudioSettleCueTick = ServerTick + (Spring ? 28 : (BombOrRocketThisTick ? 25 : 12));
		m_AudioSettleCueSent = false;
	}
	if(m_AudioSettleCuePending != 0 && !m_AudioSettleCueSent && ServerTick >= m_AudioSettleCueTick)
	{
		m_AudioSettleCueSent = true;
		m_AudioSettleCuePending = 0;
		if(Settle.m_Valid)
		{
			for(int Seat = 0; Seat < m_Session.SeatCount(); Seat++)
			{
				const int ClientId = m_Session.ClientInSeat(Seat);
				if(ClientId >= 0)
					PlayMapSound(ClientId, doudizhu::SoundForSeatSettlement(Settle, Seat));
			}
			// A watcher has no stake, so the only sensible cue is the one that says
			// the table won: the fanfare, never the consolation phrase.
			for(int Client = 0; Client < MAX_CLIENTS; Client++)
			{
				if(GameServer()->m_apPlayers[Client] == nullptr)
					continue;
				if(m_aFlow[Client] != EClientFlow::SPECTATOR)
					continue;
				PlayMapSound(Client, doudizhu::ESound::RESULT_WIN);
			}
		}
	}

	// Whose turn it is, and the last five seconds of that turn. Both are per
	// client because they are a call to act, not a fact of the table: the two
	// other seats do not need a chime to tell them it is not their turn.
	const int ActingSeat = m_Session.ActingSeat();
	const bool ActingPhase = State == doudizhu::ESessionState::BIDDING || State == doudizhu::ESessionState::ROBBING ||
				 State == doudizhu::ESessionState::REVEAL || State == doudizhu::ESessionState::PLAYING;
	if(!ActingPhase || ActingSeat < 0)
	{
		m_AudioLastTimerSec = -1;
	}
	else
	{
		const bool NewTurn = ActingSeat != m_AudioActingSeat || static_cast<int>(State) != m_AudioState;
		const int ActingClient = m_Session.ClientInSeat(ActingSeat);
		if(NewTurn)
		{
			m_AudioLastTimerSec = -1;
			if(ActingClient >= 0 && !m_Session.IsBot(ActingSeat))
				PlayMapSound(ActingClient, doudizhu::ESound::TURN_YOURS);
		}
		if(ActingClient >= 0 && !m_Session.IsBot(ActingSeat))
		{
			const int Deadline = m_Session.DeadlineTicks();
			if(Deadline > 0)
			{
				const int Seconds = Deadline / Server()->TickSpeed();
				if(Seconds >= 1 && Seconds <= 5 && Seconds != m_AudioLastTimerSec)
				{
					m_AudioLastTimerSec = Seconds;
					PlayMapSound(ActingClient, doudizhu::ESound::TIMER_TICK);
				}
			}
		}
	}

	m_AudioState = static_cast<int>(State);
	m_AudioActingSeat = ActingSeat;
}

// Table broadcasts: ready notices and action notices are queued from the same
// facts the session records, then delivered one notice per tick in each
// receiver's language. A separate queue keeps a burst of events in one tick
// from overwriting itself the way a direct SendBroadcast call would.
void CGameControllerDouDizhu::AnnounceReady(int Seat, bool Bot)
{
	if(Seat < 0 || Seat >= m_Session.SeatCount() || Seat >= doudizhu::TABLE_SEATS)
		return;
	if(!m_Session.Seat(Seat).m_Ready)
		return;
	RefreshSeatIdentity(Seat);
	QueueReadyNotice(Seat, Bot);
	log_info("doudizhu", "ready announced; seat=%d name=%s bot=%d", Seat, m_aSeatIdentity[Seat].m_aName, Bot ? 1 : 0);
}

void CGameControllerDouDizhu::QueueReadyNotice(int Seat, bool Bot)
{
	if(Seat < 0 || Seat >= m_Session.SeatCount() || Seat >= doudizhu::TABLE_SEATS)
		return;
	CNoticeEvent Event;
	Event.m_Kind = ENoticeKind::READY;
	Event.m_Seat = Seat;
	Event.m_Bot = Bot;
	if(m_aSeatIdentity[Seat].m_Valid && m_aSeatIdentity[Seat].m_aName[0] != '\0')
		str_copy(Event.m_aName, m_aSeatIdentity[Seat].m_aName, sizeof(Event.m_aName));
	else if(m_Session.IsBot(Seat) || m_Session.IsHandoff(Seat))
		str_copy(Event.m_aName, doudizhu::ServerDrivenIdentity(Seat, BotLevelForSeat(Seat)).m_aName, sizeof(Event.m_aName));
	else if(m_Session.ClientInSeat(Seat) >= 0)
		str_copy(Event.m_aName, Server()->ClientName(m_Session.ClientInSeat(Seat)), sizeof(Event.m_aName));
	else
		str_copy(Event.m_aName, doudizhu::ServerDrivenIdentity(Seat, BotLevelForSeat(Seat)).m_aName, sizeof(Event.m_aName));
	Event.m_Multiplier = 1;
	if(static_cast<int>(m_vPendingNotices.size()) >= MAX_PENDING_NOTICES)
		m_vPendingNotices.erase(m_vPendingNotices.begin());
	m_vPendingNotices.push_back(Event);
}

void CGameControllerDouDizhu::QueueTableNotice(const doudizhu::CActionRecord &Record)
{
	if(Record.m_Seat < 0 || Record.m_Seat >= m_Session.SeatCount() || Record.m_Seat >= doudizhu::TABLE_SEATS)
		return;
	CNoticeEvent Event;
	Event.m_Kind = ENoticeKind::ACTION;
	Event.m_Seat = Record.m_Seat;
	Event.m_Record = Record;
	Event.m_Multiplier = doudizhu::SessionDisplayMultiplier(m_Session);
	if(m_aSeatIdentity[Record.m_Seat].m_Valid && m_aSeatIdentity[Record.m_Seat].m_aName[0] != '\0')
		str_copy(Event.m_aName, m_aSeatIdentity[Record.m_Seat].m_aName, sizeof(Event.m_aName));
	else if(m_Session.IsBot(Record.m_Seat) || m_Session.IsHandoff(Record.m_Seat))
		str_copy(Event.m_aName, doudizhu::ServerDrivenIdentity(Record.m_Seat, BotLevelForSeat(Record.m_Seat)).m_aName, sizeof(Event.m_aName));
	else if(m_Session.ClientInSeat(Record.m_Seat) >= 0)
		str_copy(Event.m_aName, Server()->ClientName(m_Session.ClientInSeat(Record.m_Seat)), sizeof(Event.m_aName));
	else
		str_copy(Event.m_aName, doudizhu::ServerDrivenIdentity(Record.m_Seat, BotLevelForSeat(Record.m_Seat)).m_aName, sizeof(Event.m_aName));
	if(static_cast<int>(m_vPendingNotices.size()) >= MAX_PENDING_NOTICES)
		m_vPendingNotices.erase(m_vPendingNotices.begin());
	m_vPendingNotices.push_back(Event);
}

void CGameControllerDouDizhu::UpdateSessionNotices()
{
	const std::vector<doudizhu::CActionRecord> &History = m_Session.ActionHistory();
	doudizhu::CNoticeCursor Cursor;
	Cursor.m_HandIndex = m_NoticeHandIndex;
	Cursor.m_ActionCount = m_NoticeActionCount;
	const doudizhu::CNoticeScan Scan = doudizhu::ScanNoticeActions(Cursor, m_Session.HandIndex(), m_Session.State(),
		static_cast<int>(History.size()));
	for(int Index = Scan.m_Begin; Index < Scan.m_End && Index < static_cast<int>(History.size()); Index++)
	{
		const doudizhu::CActionRecord &Record = History[Index];
		if(Record.m_Type == doudizhu::EActionType::PASS || Record.m_Type == doudizhu::EActionType::DECLINE_ROB ||
			Record.m_Type == doudizhu::EActionType::READY)
			continue;
		QueueTableNotice(Record);
	}
	m_NoticeHandIndex = Scan.m_NextHandIndex;
	m_NoticeActionCount = Scan.m_NextActionCount;
}

void CGameControllerDouDizhu::FlushNotices()
{
	if(m_vPendingNotices.empty())
		return;
	const CNoticeEvent Event = m_vPendingNotices.front();
	m_vPendingNotices.erase(m_vPendingNotices.begin());
	char aBuf[256];
	int Delivered = 0;
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		if(GameServer()->m_apPlayers[Client] == nullptr)
			continue;
		if(m_aFlow[Client] != EClientFlow::LOBBY && m_aFlow[Client] != EClientFlow::SEATED &&
			m_aFlow[Client] != EClientFlow::SPECTATOR)
			continue;
		if(!Server()->ClientIngame(Client) || Server()->IsSixup(Client) || !Server()->ClientSupportsServerMaxClients(Client))
			continue;
		if(Event.m_Kind == ENoticeKind::READY)
		{
			doudizhu::FormatReadyNotice(Event.m_aName, Event.m_Seat, LanguageFor(Client), aBuf, sizeof(aBuf));
			if(aBuf[0] == '\0')
				continue;
			GameServer()->SendBroadcast(aBuf, Client, true);
		}
		else
		{
			if(!doudizhu::NoticeUsesMultiplier(Event.m_Record) && Event.m_Record.m_Type != doudizhu::EActionType::PLAY)
				continue;
			doudizhu::FormatTableEventNotice(Event.m_Record, Event.m_aName, Event.m_Multiplier, LanguageFor(Client), aBuf, sizeof(aBuf));
			if(aBuf[0] == '\0')
				continue;
			GameServer()->SendBroadcast(aBuf, Client, true);
		}
		Delivered++;
	}
	if(Delivered > 0)
		log_info("doudizhu", "notice delivered; kind=%d seat=%d delivered=%d", static_cast<int>(Event.m_Kind), Event.m_Seat, Delivered);
}

bool CGameControllerDouDizhu::ReadyHeartPositionForViewer(int ClientId, int Seat, vec2 *pOut) const
{
	if(pOut == nullptr)
		return false;
	if(Seat < 0 || Seat >= m_Session.SeatCount() || Seat >= doudizhu::TABLE_SEATS)
		return false;
	if(m_Session.State() != ESessionState::LOBBY || !m_Session.Seat(Seat).m_Ready)
		return false;
	if(ClientId == SERVER_DEMO_CLIENT)
	{
		*pOut = doudizhu::ReadyHeartWorldPosition(doudizhu::ERegion::TABLE, -1, Seat, m_Session.SeatCount());
		return true;
	}
	if(ClientId < 0 || ClientId >= MAX_CLIENTS || GameServer()->m_apPlayers[ClientId] == nullptr)
		return false;
	if(Server()->IsSixup(ClientId) || !Server()->ClientSupportsServerMaxClients(ClientId))
		return false;
	const doudizhu::ERegion Region = RegionForClient(ClientId);
	if(Region != doudizhu::ERegion::TABLE && Region != doudizhu::ERegion::LOBBY)
		return false;
	const int ViewerSeat = m_Session.SeatOfClient(ClientId);
	*pOut = doudizhu::ReadyHeartWorldPosition(Region, ViewerSeat, Seat, m_Session.SeatCount());
	return true;
}

void CGameControllerDouDizhu::UpdateReadyHearts()
{
	const int Active = std::min(m_Session.SeatCount(), doudizhu::TABLE_SEATS);
	for(int Seat = 0; Seat < Active; Seat++)
	{
		if(m_apReadyHearts[Seat] == nullptr)
			m_apReadyHearts[Seat] = new CReadyHeartEntity(&GameServer()->m_World, this, Seat);
	}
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
	case EClientFlow::LANGUAGE: return doudizhu::ERegion::LANGUAGE;
	case EClientFlow::RESOURCE: return doudizhu::ERegion::RESOURCE;
	case EClientFlow::VERIFICATION: return doudizhu::ERegion::VERIFICATION;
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
	if(!m_aLanguageChosen[ClientId])
		return EClientFlow::LANGUAGE;
	// Answering the code is its own flow and has to be decided before the room
	// check below: a verifying client has not entered the lobby yet, so the
	// resource branch would otherwise claim it back every tick and the code room
	// would be unreachable. The room reports the phase, so this stays a single
	// source of truth and survives a map reset.
	if(m_ResourceRoom.IsVerifying(ClientId))
		return EClientFlow::VERIFICATION;
	if(g_Config.m_SvDdzResourceRoom && !m_ResourceRoom.HasEnteredLobby(ClientId))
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
	const EClientFlow Previous = m_aFlow[ClientId];
	m_aFlow[ClientId] = Flow;
	m_aRegion[ClientId] = RegionForClient(ClientId);
	m_aEmoticonRoutes[ClientId].Clear();
	m_aItemWheel[ClientId].Clear();
	if(Previous == EClientFlow::LANGUAGE && Flow != EClientFlow::LANGUAGE && GameServer()->m_apPlayers[ClientId] != nullptr)
		GameServer()->SendBroadcast("", ClientId, true);
	if(Flow == EClientFlow::LANGUAGE)
		m_aNextLanguageBroadcastTick[ClientId] = 0;
	// The lobby entry wait belongs to the view: a client that arrives in the lobby
	// after loading, or comes back from the table, gets the full window again.
	m_aTestLobbySeen[ClientId] = 0;
	// A view change invalidates every gesture that started in the previous one:
	// the same held button must not press the button that happens to be under the
	// cursor in the new view.
	EndDrag(ClientId);
	m_aFireHeld[ClientId] = false;
	// Re-base the room filter after ResetInput() closed any held fire state.
	m_aInputClickGate[ClientId].RequireRelease();
	m_aInputHoldGate[ClientId].RequireRelease();
	if(CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId])
	{
		if(CCharacter *pChr = pPlayer->GetCharacter())
		{
			UpdateCharacterInteraction(pChr, Flow);
			pChr->ResetHook();
			GameServer()->m_World.ReleaseHooked(ClientId);
			pChr->ResetInput();
		}
	}
	RebaseRoomFireFilter(ClientId);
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
	if(pPlayer == nullptr || !Server()->ClientIngame(ClientId) || pPlayer->GetTeam() == TEAM_SPECTATORS)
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
	{
		pCharacter->ResetHook();
		GameServer()->m_World.ReleaseHooked(ClientId);
		pCharacter->SetPosition(Origin);
	}
	pCharacter->SetVelocity(vec2(0.0f, 0.0f));
}

bool CGameControllerDouDizhu::SeatDelegated(int Seat) const
{
	return Seat >= 0 && Seat < MAX_SEATS && m_aSeatDelegate[Seat];
}

bool CGameControllerDouDizhu::IsSeatDriven(int Seat) const
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return false;
	return doudizhu::IsSeatDriven(m_Session.IsBot(Seat), m_Session.IsHandoff(Seat), m_aSeatDelegate[Seat]);
}

void CGameControllerDouDizhu::ClearSeatDelegate(int Seat)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	m_aSeatDelegate[Seat] = false;
	m_aSeatDrivenDisplay[Seat] = IsSeatDriven(Seat);
}

bool CGameControllerDouDizhu::ToggleSeatDelegate(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS || GameServer()->m_apPlayers[ClientId] == nullptr)
		return false;
	const int Seat = m_Session.SeatOfClient(ClientId);
	if(Seat < 0 || Seat >= MAX_SEATS || !IsSeatedClient(ClientId))
	{
		SayLang(ClientId, "doudizhu: take a seat first to delegate it to AI.", "斗地主：请先入座再使用托管。");
		return false;
	}
	if(m_Session.IsBot(Seat) || m_Session.IsHandoff(Seat))
		return false;
	const bool Enable = !m_aSeatDelegate[Seat];
	m_aSeatDelegate[Seat] = Enable;
	m_aSeatDrivenDisplay[Seat] = IsSeatDriven(Seat);
	if(Enable)
		m_aBotLevel[Seat] = ResolveBotLevel(Seat);
	m_aLookTargetSeat[Seat] = -1;
	m_aLookTarget[Seat] = {};
	ClearSelection(Seat);
	m_BotThink.Reset();
	m_BotRetryTick = -1;
	EndDrag(ClientId);
	m_aFireHeld[ClientId] = false;
	m_aInputClickGate[ClientId].RequireRelease();
	m_aInputHoldGate[ClientId].RequireRelease();
	if(Enable)
	{
		SayLang(ClientId, "doudizhu: AI takeover enabled. Click RESUME or the Auto button to play again.",
			"斗地主：已开启托管，AI 会代打；点「恢复」可重新操作。");
		EmitSeatEffect(Seat, ClientId, 2);
	}
	else
	{
		SayLang(ClientId, "doudizhu: you resumed control of your seat.", "斗地主：已恢复操作。");
		EmitSeatEffect(Seat, ClientId, 3);
	}
	log_info("doudizhu", "seat delegate; seat=%d client_id=%d enabled=%d level=%s", Seat, ClientId, Enable ? 1 : 0,
		doudizhu::BotLevelName(m_aBotLevel[Seat]));
	return true;
}

void CGameControllerDouDizhu::EmitSeatEffect(int Seat, int ClientId, int Kind)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	for(int Viewer = 0; Viewer < MAX_CLIENTS; Viewer++)
	{
		if(GameServer()->m_apPlayers[Viewer] == nullptr)
			continue;
		if(!Server()->ClientIngame(Viewer) || Server()->IsSixup(Viewer) || !Server()->ClientSupportsServerMaxClients(Viewer))
			continue;
		const EClientFlow Flow = m_aFlow[Viewer];
		if(Flow != EClientFlow::SEATED && Flow != EClientFlow::SPECTATOR && Flow != EClientFlow::LOBBY)
			continue;
		vec2 Pos;
		if(Flow == EClientFlow::LOBBY)
		{
			float X = 0.0f, Y = 0.0f;
			doudizhu::CLayout::LobbySeatOffset(Seat, &X, &Y);
			Pos = doudizhu::LOBBY_ORIGIN + vec2(X, Y - 38.0f);
		}
		else
		{
			const int ViewerSeat = Flow == EClientFlow::SEATED ? m_Session.SeatOfClient(Viewer) : -1;
			Pos = doudizhu::TABLE_ORIGIN + doudizhu::SeatEffectPosition(ViewerSeat, Seat, m_Session.SeatCount());
		}
		CClientMask Mask;
		Mask.reset();
		Mask.set(Viewer);
		if(Kind == 0)
			GameServer()->CreatePlayerSpawn(Pos, Mask);
		else if(Kind == 1)
			GameServer()->CreateDeath(Pos, ClientId, Mask);
		else if(Kind == 2)
			GameServer()->CreateBirthdayEffect(Pos, Mask);
		else if(Kind == 3)
			GameServer()->CreateFinishEffect(Pos, Mask);
	}
}

bool CGameControllerDouDizhu::ItemPositionForViewer(int ClientId, int FromSeat, int FromSpectatorSlot, int ToSeat,
	int ToSpectatorSlot, float Elapsed, float Duration, vec2 *pOut) const
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS || pOut == nullptr)
		return false;
	const EClientFlow Flow = m_aFlow[ClientId];
	if(Flow != EClientFlow::SEATED && Flow != EClientFlow::SPECTATOR)
		return false;
	const int ViewerSeat = Flow == EClientFlow::SEATED ? m_Session.SeatOfClient(ClientId) : -1;
	return doudizhu::ResolveItemTrajectory(ViewerSeat, m_Session.SeatCount(), FromSeat, FromSpectatorSlot, ToSeat, ToSpectatorSlot,
		Elapsed, Duration, pOut);
}

void CGameControllerDouDizhu::ItemImpact(int FromSeat, int FromSpectatorSlot, int ToSeat, int ToSpectatorSlot)
{
	for(int Viewer = 0; Viewer < MAX_CLIENTS; Viewer++)
	{
		if(GameServer()->m_apPlayers[Viewer] == nullptr)
			continue;
		if(!Server()->ClientIngame(Viewer) || Server()->IsSixup(Viewer) || !Server()->ClientSupportsServerMaxClients(Viewer))
			continue;
		const EClientFlow Flow = m_aFlow[Viewer];
		if(Flow != EClientFlow::SEATED && Flow != EClientFlow::SPECTATOR && Flow != EClientFlow::LOBBY)
			continue;
		vec2 Pos;
		if(Flow == EClientFlow::LOBBY)
		{
			if(ToSeat < 0)
				continue;
			float X = 0.0f, Y = 0.0f;
			doudizhu::CLayout::LobbySeatOffset(ToSeat, &X, &Y);
			Pos = doudizhu::LOBBY_ORIGIN + vec2(X, Y - 38.0f);
		}
		else
		{
			const int ViewerSeat = Flow == EClientFlow::SEATED ? m_Session.SeatOfClient(Viewer) : -1;
			if(ToSeat >= 0)
				Pos = doudizhu::TABLE_ORIGIN + doudizhu::SeatEffectPosition(ViewerSeat, ToSeat, m_Session.SeatCount());
			else if(ToSpectatorSlot >= 0)
				Pos = doudizhu::TABLE_ORIGIN + doudizhu::SpectatorEffectPosition(ToSpectatorSlot);
			else
				continue;
		}
		CClientMask Mask;
		Mask.reset();
		Mask.set(Viewer);
		GameServer()->CreateHammerHit(Pos, Mask);
	}
}

void CGameControllerDouDizhu::ClearItemWheel(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	m_aItemWheel[ClientId].Clear();
}

void CGameControllerDouDizhu::TickItemProjectiles(int NowTick)
{
	doudizhu::CItemProjectileImpact aImpacts[doudizhu::CItemProjectilePool::MAX_ACTIVE];
	const int Count = m_ItemProjectiles.Tick(NowTick, aImpacts, doudizhu::CItemProjectilePool::MAX_ACTIVE);
	for(int Index = 0; Index < Count; Index++)
		ItemImpact(aImpacts[Index].m_FromSeat, aImpacts[Index].m_FromSpectatorSlot, aImpacts[Index].m_ToSeat, aImpacts[Index].m_ToSpectatorSlot);
}

void CGameControllerDouDizhu::SnapItemProjectiles(int SnappingClient, EClientFlow Flow, int ServerTick, bool *pUsedSnapIds)
{
	if(SnappingClient < 0 || SnappingClient >= MAX_CLIENTS)
		return;
	if(Flow != EClientFlow::SEATED && Flow != EClientFlow::SPECTATOR)
	{
		m_ItemProjectiles.ClearViewer(SnappingClient);
		return;
	}
	if(GameServer()->GetClientVersion(SnappingClient) < VERSION_DDNET_ENTITY_NETOBJS ||
		!Server()->ClientSupportsServerMaxClients(SnappingClient))
	{
		m_ItemProjectiles.ClearViewer(SnappingClient);
		return;
	}

	// Reserve real players, projected UI slots and every id already emitted in
	// this snapshot. A projectile id must never share a snapshot key with any
	// other object, and must stay inside [0, MAX_CLIENTS).
	bool aReserved[MAX_CLIENTS] = {};
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
		aReserved[Client] = pUsedSnapIds != nullptr ? pUsedSnapIds[Client] : m_aClientOccupied[Client];
	aReserved[SnappingClient] = true;
	for(int Slot = 0; Slot < doudizhu::CVisualId::COUNT; Slot++)
	{
		const int VisualId = m_aVisualId[Slot];
		if(VisualId >= 0 && VisualId < MAX_CLIENTS)
			aReserved[VisualId] = true;
	}

	int aSnapIds[doudizhu::CItemProjectilePool::MAX_ACTIVE];
	m_ItemProjectiles.ResolveViewerSnapIds(SnappingClient, aReserved, aSnapIds);
	for(int Index = 0; Index < doudizhu::CItemProjectilePool::MAX_ACTIVE; Index++)
	{
		const int Id = aSnapIds[Index];
		if(Id < 0 || Id >= MAX_CLIENTS || (pUsedSnapIds != nullptr && pUsedSnapIds[Id]))
			continue;
		const doudizhu::CActiveItemProjectile &Proj = m_ItemProjectiles.Slot(Index);
		if(!Proj.m_Active)
			continue;
		const int Elapsed = std::max(0, ServerTick - Proj.m_StartTick);
		vec2 Pos;
		if(!ItemPositionForViewer(SnappingClient, Proj.m_FromSeat, Proj.m_FromSpectatorSlot, Proj.m_ToSeat, Proj.m_ToSpectatorSlot,
			   static_cast<float>(Elapsed), static_cast<float>(doudizhu::CItemProjectilePool::FLIGHT_TICKS), &Pos))
			continue;
		if(pUsedSnapIds != nullptr)
			pUsedSnapIds[Id] = true;
		const vec2 World = doudizhu::TABLE_ORIGIN + Pos;

		CNetObj_ClientInfo ClientInfo = {};
		StrToInts(ClientInfo.m_aName, std::size(ClientInfo.m_aName), "");
		StrToInts(ClientInfo.m_aClan, std::size(ClientInfo.m_aClan), "");
		ClientInfo.m_Country = -1;
		StrToInts(ClientInfo.m_aSkin, std::size(ClientInfo.m_aSkin),
			doudizhu::ItemSkinName(static_cast<doudizhu::EItemKind>(Proj.m_ItemKind)));
		ClientInfo.m_UseCustomColor = 0;
		ClientInfo.m_ColorBody = 0;
		ClientInfo.m_ColorFeet = 0;
		Server()->SnapNewItem(Id, ClientInfo);

		CNetObj_PlayerInfo PlayerInfo = {};
		PlayerInfo.m_Local = 0;
		PlayerInfo.m_ClientId = Id;
		PlayerInfo.m_Team = TEAM_BLUE;
		PlayerInfo.m_Score = 0;
		PlayerInfo.m_Latency = 0;
		Server()->SnapNewItem(Id, PlayerInfo);

		CNetObj_Character Character;
		doudizhu::FillProjectedCharacter(Character, round_to_int(World.x), round_to_int(World.y), 0, 0, 0, EMOTE_NORMAL);
		Server()->SnapNewItem(Id, Character);

		CNetObj_DDNetCharacter DDNetCharacter = {};
		DDNetCharacter.m_Flags = doudizhu::ProjectedCharacterFlags();
		DDNetCharacter.m_FreezeEnd = 0;
		DDNetCharacter.m_Jumps = 2;
		DDNetCharacter.m_TeleCheckpoint = -1;
		DDNetCharacter.m_StrongWeakId = Id;
		DDNetCharacter.m_JumpedTotal = 0;
		DDNetCharacter.m_NinjaActivationTick = -1;
		DDNetCharacter.m_FreezeStart = 0;
		DDNetCharacter.m_TargetX = 0;
		DDNetCharacter.m_TargetY = 100;
		DDNetCharacter.m_TuneZoneOverride = TuneZone::OVERRIDE_NONE;
		Server()->SnapNewItem(Id, DDNetCharacter);
	}
}

void CGameControllerDouDizhu::UpdateItemWheelHover(int ClientId, int NowTick, bool RefreshSpectators)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS || GameServer()->m_apPlayers[ClientId] == nullptr)
		return;
	const EClientFlow Flow = m_aFlow[ClientId];
	const bool Allowed = (Flow == EClientFlow::SEATED || Flow == EClientFlow::SPECTATOR) &&
		!HasUiFocus(m_aLastInput[ClientId].m_PlayerFlags) && !m_aDragging[ClientId];
	if(!Allowed)
	{
		m_aItemWheel[ClientId].Clear();
		return;
	}
	const int ViewerSeat = Flow == EClientFlow::SEATED ? m_Session.SeatOfClient(ClientId) : -1;
	if(Flow == EClientFlow::SEATED && ViewerSeat < 0)
	{
		m_aItemWheel[ClientId].Clear();
		return;
	}
	if(RefreshSpectators)
		UpdateSpectatorVisuals();
	bool aOccupied[MAX_SEATS] = {};
	int aClients[MAX_SEATS] = {-1, -1, -1, -1};
	bool aBots[MAX_SEATS] = {};
	bool aHandoffs[MAX_SEATS] = {};
	const int SeatCount = std::min(m_Session.SeatCount(), TABLE_SEATS);
	for(int Seat = 0; Seat < SeatCount; Seat++)
	{
		const CSeatState &SeatState = m_Session.Seat(Seat);
		aOccupied[Seat] = ItemWheelSeatOccupied(m_Session, Seat);
		aClients[Seat] = SeatState.m_Bot ? -1 : SeatState.m_ClientId;
		aBots[Seat] = m_Session.IsBot(Seat);
		aHandoffs[Seat] = m_Session.IsHandoff(Seat);
	}
	const vec2 Target = ViewerRelativeTarget(ClientId);
	StepItemWheelHover(m_aItemWheel[ClientId], NowTick, true, ViewerSeat, SeatCount, ClientId, Target.x, Target.y,
		aOccupied, aClients, aBots, aHandoffs, m_aSeatIdentity, m_ProjectionInput.m_aSpectators,
		m_ProjectionInput.m_SpectatorCount);
}

void CGameControllerDouDizhu::ApplyItemWheelToProjectionInput(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	m_ProjectionInput.m_ItemWheelVisible = false;
	m_ProjectionInput.m_ItemWheelTargetIsSpectator = false;
	m_ProjectionInput.m_ItemWheelTargetSeat = -1;
	m_ProjectionInput.m_ItemWheelTargetSpectatorSlot = -1;
	const CItemWheelState &Wheel = m_aItemWheel[ClientId];
	if(!Wheel.m_Active)
		return;
	const int ViewerSeat = m_aFlow[ClientId] == EClientFlow::SEATED ? m_Session.SeatOfClient(ClientId) : -1;
	const int SeatCount = std::min(m_Session.SeatCount(), TABLE_SEATS);
	bool aOccupied[MAX_SEATS] = {};
	int aClients[MAX_SEATS] = {-1, -1, -1, -1};
	bool aBots[MAX_SEATS] = {};
	bool aHandoffs[MAX_SEATS] = {};
	for(int Seat = 0; Seat < SeatCount; Seat++)
	{
		const CSeatState &SeatState = m_Session.Seat(Seat);
		aOccupied[Seat] = ItemWheelSeatOccupied(m_Session, Seat);
		aClients[Seat] = SeatState.m_Bot ? -1 : SeatState.m_ClientId;
		aBots[Seat] = m_Session.IsBot(Seat);
		aHandoffs[Seat] = m_Session.IsHandoff(Seat);
	}
	const CItemWheelTargetInfo Info = ResolveActiveItemWheelTarget(Wheel, ViewerSeat, SeatCount, ClientId, aOccupied,
		aClients, aBots, aHandoffs, m_aSeatIdentity, m_ProjectionInput.m_aSpectators,
		m_ProjectionInput.m_SpectatorCount);
	if(!Info.m_Valid)
	{
		m_aItemWheel[ClientId].Clear();
		return;
	}
	m_ProjectionInput.m_ItemWheelVisible = true;
	m_ProjectionInput.m_ItemWheelTargetIsSpectator = Info.m_IsSpectator;
	m_ProjectionInput.m_ItemWheelTargetSeat = Info.m_Seat;
	m_ProjectionInput.m_ItemWheelTargetSpectatorSlot = Info.m_SpectatorSlot;
}

bool CGameControllerDouDizhu::HandleItemWheelClick(int ClientId, const vec2 &ViewerTarget, int NowTick)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	UpdateItemWheelHover(ClientId, NowTick, true);
	if(!m_aItemWheel[ClientId].m_Active)
		return false;
	const int ViewerSeat = m_aFlow[ClientId] == EClientFlow::SEATED ? m_Session.SeatOfClient(ClientId) : -1;
	const int SeatCount = std::min(m_Session.SeatCount(), TABLE_SEATS);
	bool aOccupied[MAX_SEATS] = {};
	int aClients[MAX_SEATS] = {-1, -1, -1, -1};
	bool aBots[MAX_SEATS] = {};
	bool aHandoffs[MAX_SEATS] = {};
	for(int Seat = 0; Seat < SeatCount; Seat++)
	{
		const CSeatState &SeatState = m_Session.Seat(Seat);
		aOccupied[Seat] = ItemWheelSeatOccupied(m_Session, Seat);
		aClients[Seat] = SeatState.m_Bot ? -1 : SeatState.m_ClientId;
		aBots[Seat] = m_Session.IsBot(Seat);
		aHandoffs[Seat] = m_Session.IsHandoff(Seat);
	}
	const CItemWheelTargetInfo Info = ResolveActiveItemWheelTarget(m_aItemWheel[ClientId], ViewerSeat, SeatCount, ClientId,
		aOccupied, aClients, aBots, aHandoffs, m_aSeatIdentity, m_ProjectionInput.m_aSpectators,
		m_ProjectionInput.m_SpectatorCount);
	if(!Info.m_Valid)
	{
		m_aItemWheel[ClientId].Clear();
		return false;
	}
	const int Option = HitTestItemWheelOption(Info.m_IsSpectator, Info.m_TargetX, Info.m_TargetY, ViewerTarget.x, ViewerTarget.y);
	if(Option >= 0)
	{
		const EItemKind Item = Option == 0 ? EItemKind::EGG : EItemKind::TOMATO;
		CItemTarget Target;
		Target.m_Kind = m_aItemWheel[ClientId].m_TargetKind;
		Target.m_Seat = m_aItemWheel[ClientId].m_TargetSeat;
		Target.m_ClientId = m_aItemWheel[ClientId].m_TargetClientId;
		TryPurchaseItem(ClientId, Item, Target);
		m_aItemWheel[ClientId].m_LastHoverTick = NowTick;
		return true;
	}
	if(length(vec2(ViewerTarget.x - Info.m_TargetX, ViewerTarget.y - Info.m_TargetY)) > CLayout::ITEM_TARGET_HIT_RADIUS)
		m_aItemWheel[ClientId].Clear();
	return false;
}

bool CGameControllerDouDizhu::TryPurchaseItem(int ClientId, doudizhu::EItemKind Item, const doudizhu::CItemTarget &Target)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	const int ViewerSeat = IsSeatedClient(ClientId) ? m_Session.SeatOfClient(ClientId) : -1;
	if(ViewerSeat < 0 && m_aFlow[ClientId] != EClientFlow::SPECTATOR)
		return false;
	if(m_aItemPending[ClientId])
	{
		SayLang(ClientId, "doudizhu: previous item purchase is still being processed.", "斗地主：上一笔道具购买仍在处理中。");
		return true;
	}
	if(Target.m_Kind == EItemTargetKind::SEAT)
	{
		const int Seat = Target.m_Seat;
		if(Seat < 0 || Seat >= m_Session.SeatCount() || !ItemWheelSeatOccupied(m_Session, Seat))
		{
			SayLang(ClientId, "doudizhu: that seat is empty.", "斗地主：该座位为空。");
			return true;
		}
		if(ViewerSeat >= 0 && Seat == ViewerSeat)
			return false;
	}
	else if(Target.m_Kind == EItemTargetKind::SPECTATOR)
	{
		const int TargetClient = Target.m_ClientId;
		if(TargetClient < 0 || TargetClient >= MAX_CLIENTS || TargetClient == ClientId ||
			GameServer()->m_apPlayers[TargetClient] == nullptr || m_aFlow[TargetClient] != EClientFlow::SPECTATOR)
		{
			SayLang(ClientId, "doudizhu: that watcher is no longer available.", "斗地主：该旁观者已不可用。");
			return true;
		}
	}
	else
		return false;
	if(m_Points == nullptr || !m_Points->IsLoaded(ClientId))
	{
		SayLang(ClientId, "doudizhu: beans are still loading, try again shortly.", "斗地主：欢乐豆仍在加载，请稍后再试。");
		return true;
	}
	const int Price = doudizhu::ItemPrice(Item);
	char aKey[65];
	str_format(aKey, sizeof(aKey), "item-%08x-%d-%08x", m_aItemNonce[ClientId], ClientId, ++m_aItemSequence[ClientId]);
	char aTargetName[MAX_NAME_LENGTH] = "";
	if(Target.m_Kind == EItemTargetKind::SEAT)
		str_copy(aTargetName, m_aSeatIdentity[Target.m_Seat].m_aName, sizeof(aTargetName));
	else
		str_copy(aTargetName, Server()->ClientName(Target.m_ClientId), sizeof(aTargetName));
	if(aTargetName[0] == '\0')
		str_copy(aTargetName, "?");
	if(!m_Points->SubmitItemPurchase(ClientId, static_cast<int>(m_aItemNonce[ClientId]), aKey, static_cast<int>(Item), Price,
		   Target.m_Seat, Target.m_ClientId, aTargetName, Server()->Tick()))
	{
		SayLang(ClientId, "doudizhu: purchase could not be queued, try again.", "斗地主：道具购买未能入队，请重试。");
		return true;
	}
	m_aItemPending[ClientId] = true;
	return true;
}

void CGameControllerDouDizhu::ProcessItemResults()
{
	if(m_Points == nullptr)
		return;
	UpdateSpectatorVisuals();
	CItemPurchaseResult Result;
	while(m_Points->TakeItemResult(&Result))
	{
		if(Result.m_ClientId < 0 || Result.m_ClientId >= MAX_CLIENTS)
			continue;
		// The client id can be reused by a new connection before a result
		// arrives. Only clear pending for the connection that submitted it, and
		// only show effects/whispers when the bound name is still the buyer.
		const bool CurrentConnection = static_cast<uint32_t>(Result.m_Generation) == m_aItemNonce[Result.m_ClientId];
		if(!CurrentConnection)
		{
			log_info("doudizhu", "item result skipped, connection changed; client_id=%d key=%s committed=%d",
				Result.m_ClientId, Result.m_aKey, Result.m_Committed ? 1 : 0);
			continue;
		}
		m_aItemPending[Result.m_ClientId] = false;
		const bool SameBuyer = GameServer()->m_apPlayers[Result.m_ClientId] != nullptr &&
			str_comp(m_Points->BoundName(Result.m_ClientId), Result.m_aBuyerName) == 0 &&
			str_comp(Server()->ClientName(Result.m_ClientId), Result.m_aBuyerName) == 0;
		if(!SameBuyer)
		{
			log_info("doudizhu", "item result skipped, buyer name changed; client_id=%d key=%s committed=%d",
				Result.m_ClientId, Result.m_aKey, Result.m_Committed ? 1 : 0);
			continue;
		}
		if(Result.m_Failed || !Result.m_Committed)
		{
			QueueSystemWhisper(Result.m_ClientId, "doudizhu: item purchase failed; no beans were charged.",
				"斗地主：道具购买失败，未扣除欢乐豆。");
			continue;
		}
		const EItemKind Item = static_cast<EItemKind>(Result.m_ItemKind);
		if(Result.m_ItemKind < 0 || Result.m_ItemKind >= static_cast<int>(EItemKind::COUNT))
			continue;
		const int FromSeat = IsSeatedClient(Result.m_ClientId) ? m_Session.SeatOfClient(Result.m_ClientId) : -1;
		int FromSlot = -1;
		if(FromSeat < 0)
		{
			for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
			{
				if(m_ProjectionInput.m_aSpectators[Index].m_ClientId == Result.m_ClientId)
				{
					FromSlot = Index;
					break;
				}
			}
			// A watcher beyond the first five has no personal avatar; start the
			// display projectile from the overflow position rather than dropping it.
			if(FromSlot < 0 && m_aFlow[Result.m_ClientId] == EClientFlow::SPECTATOR &&
				m_ProjectionInput.m_SpectatorCount > CVisualId::SPECTATORS_SHOWN)
				FromSlot = CVisualId::SPECTATOR_OVERFLOW;
		}
		int ToSeat = Result.m_TargetSeat;
		int ToSlot = -1;
		if(ToSeat < 0 && Result.m_TargetClient >= 0)
		{
			for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
			{
				if(m_ProjectionInput.m_aSpectators[Index].m_ClientId == Result.m_TargetClient)
				{
					ToSlot = Index;
					break;
				}
			}
		}
		if(FromSeat >= 0 || FromSlot >= 0)
		{
			doudizhu::CItemProjectileImpact Evicted;
			if(m_ItemProjectiles.Spawn(Result.m_ItemKind, FromSeat, FromSlot, ToSeat, ToSlot, Server()->Tick(), &Evicted))
				ItemImpact(Evicted.m_FromSeat, Evicted.m_FromSpectatorSlot, Evicted.m_ToSeat, Evicted.m_ToSpectatorSlot);
		}
		if(ToSeat >= 0 && IsPureBotSeat(ToSeat))
		{
			const EItemTargetKind ThrowerKind = FromSeat >= 0 ? EItemTargetKind::SEAT :
				(FromSlot >= 0 && FromSlot < CVisualId::SPECTATORS_SHOWN ? EItemTargetKind::SPECTATOR : EItemTargetKind::NONE);
			m_BotSocial.OnBotHitByItem(ToSeat, BotLevelForSeat(ToSeat), Item, ThrowerKind, FromSeat,
				Result.m_ClientId, FromSlot, false, Server()->Tick());
		}
		const char *pItemEn = doudizhu::ItemEnglishName(Item);
		const char *pItemZh = doudizhu::ItemChineseName(Item);
		const int SeatClient = (Result.m_TargetSeat >= 0 && Result.m_TargetSeat < m_Session.SeatCount()) ?
			m_Session.ClientInSeat(Result.m_TargetSeat) :
			-1;
		const bool SeatBot = Result.m_TargetSeat >= 0 && Result.m_TargetSeat < m_Session.SeatCount() &&
			m_Session.IsBot(Result.m_TargetSeat);
		const bool SeatHandoff = Result.m_TargetSeat >= 0 && Result.m_TargetSeat < m_Session.SeatCount() &&
			m_Session.IsHandoff(Result.m_TargetSeat);
		const bool SeatConnected = Result.m_TargetSeat >= 0 && Result.m_TargetSeat < m_Session.SeatCount() &&
			m_Session.Seat(Result.m_TargetSeat).m_Connected;
		const int HitClient = doudizhu::ResolveItemTargetClientId(Result.m_TargetSeat, Result.m_TargetClient,
			SeatClient, SeatBot, SeatHandoff, SeatConnected);
		if(HitClient >= 0 && HitClient < MAX_CLIENTS &&
			GameServer()->m_apPlayers[HitClient] != nullptr &&
			Server()->ClientIngame(HitClient) &&
			!Server()->IsSixup(HitClient) &&
			Server()->ClientSupportsServerMaxClients(HitClient) &&
			(m_aFlow[HitClient] == EClientFlow::SEATED || m_aFlow[HitClient] == EClientFlow::SPECTATOR || m_aFlow[HitClient] == EClientFlow::LOBBY) &&
			str_comp(Server()->ClientName(HitClient), Result.m_aTargetName) == 0)
		{
			char aHitEn[192], aHitZh[192];
			str_format(aHitEn, sizeof(aHitEn), "%s threw %s at you", Server()->ClientName(Result.m_ClientId), pItemEn);
			str_format(aHitZh, sizeof(aHitZh), "%s 向你扔了%s", Server()->ClientName(Result.m_ClientId), pItemZh);
			GameServer()->SendBroadcast(LanguageFor(HitClient) == ELanguage::ZH ? aHitZh : aHitEn, HitClient, true);
			QueueSystemWhisper(HitClient, aHitEn, aHitZh);
		}
		char aEn[160], aZh[160];
		str_format(aEn, sizeof(aEn), "doudizhu: bought %s for %d beans. Balance: %lld", pItemEn, Result.m_Price,
			static_cast<long long>(Result.m_Points));
		str_format(aZh, sizeof(aZh), "斗地主：购买%s花费 %d 欢乐豆。当前余额：%lld", pItemZh, Result.m_Price,
			static_cast<long long>(Result.m_Points));
		QueueSystemWhisper(Result.m_ClientId, aEn, aZh);
		log_info("doudizhu", "item thrown; client_id=%d item=%s target_seat=%d target_client=%d target=%s price=%d points=%lld",
			Result.m_ClientId, pItemEn, Result.m_TargetSeat, Result.m_TargetClient, Result.m_aTargetName, Result.m_Price,
			static_cast<long long>(Result.m_Points));
	}
}

// Copies the display identity of every seat from the fact that currently owns
// it: a real client while it holds the seat, the last known identity of that
// seat after a handoff, and a generated label for a server driven seat.
void CGameControllerDouDizhu::UpdateSeatIdentities()
{
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
		m_aSeatDrivenDisplay[Seat] = IsSeatDriven(Seat);
	for(int Seat = 0; Seat < m_Session.SeatCount(); Seat++)
		RefreshSeatIdentity(Seat);
}

// The score the projection shows per seat. A seat held by a client shows that
// client's beans; a seat the server finished for a player who left keeps the
// total the departed name earned, because the delta of the hand was earned under
// that name and the database stores it there. A seat that never had a human
// owner shows nothing.
void CGameControllerDouDizhu::UpdateSeatPoints()
{
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		if(Seat >= m_Session.SeatCount())
		{
			m_aSeatPoints[Seat] = 0;
			continue;
		}
		const int ClientId = m_Session.ClientInSeat(Seat);
		if(ClientId >= 0 && !m_Session.IsBot(Seat))
		{
			m_aSeatPoints[Seat] = m_Points != nullptr ? m_Points->Score(ClientId) : 0;
			continue;
		}
		int64_t Points = 0;
		if(m_aSeatOwnerName[Seat][0] != '\0' && m_Points != nullptr && m_Points->ScoreForName(m_aSeatOwnerName[Seat], &Points))
		{
			m_aSeatPoints[Seat] = Points;
			continue;
		}
		m_aSeatPoints[Seat] = 0;
		// A map reset ends every countdown: the seats are about to be cleared and
		// a reminder of the previous map would arrive in a fresh lobby.
		CancelAutoReady(Seat);
	}
}

bool CGameControllerDouDizhu::IsPureBotSeat(int Seat) const
{
	if(Seat < 0 || Seat >= m_Session.SeatCount())
		return false;
	return (m_Session.IsBot(Seat) || m_Session.IsHandoff(Seat)) && !SeatDelegated(Seat);
}

void CGameControllerDouDizhu::EmitBotEmoticon(int BotSeat, int Emoticon)
{
	if(BotSeat < 0 || BotSeat >= m_Session.SeatCount() || Emoticon < 0)
		return;
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		if(GameServer()->m_apPlayers[Client] == nullptr)
			continue;
		if(!Server()->ClientIngame(Client) || Server()->IsSixup(Client) || !Server()->ClientSupportsServerMaxClients(Client))
			continue;
		const bool ReceiverSeesSeats = m_aFlow[Client] == EClientFlow::SEATED ||
			m_aFlow[Client] == EClientFlow::SPECTATOR ||
			m_aFlow[Client] == EClientFlow::LOBBY;
		const int VisualId = doudizhu::ResolveSeatEmoticonVisualId(BotSeat, ReceiverSeesSeats, m_aEmoticonRoutes[Client]);
		if(VisualId >= 0)
			GameServer()->SendEmoticon(VisualId, Emoticon, Client);
	}
}

void CGameControllerDouDizhu::DispatchBotSocialThrow(const doudizhu::CBotSocialEvent &Event, int NowTick)
{
	if(!IsPureBotSeat(Event.m_BotSeat) || m_Session.State() == ESessionState::LOBBY)
		return;
	const int ItemIndex = static_cast<int>(Event.m_Item);
	if(ItemIndex < 0 || ItemIndex >= static_cast<int>(EItemKind::COUNT))
		return;

	const char *pBotName = doudizhu::BotIdentityName(BotLevelForSeat(Event.m_BotSeat));
	const char *pItemEn = doudizhu::ItemEnglishName(Event.m_Item);
	const char *pItemZh = doudizhu::ItemChineseName(Event.m_Item);

	auto NotifyHitHuman = [&](int HitClient) {
		if(HitClient < 0 || HitClient >= MAX_CLIENTS)
			return;
		if(GameServer()->m_apPlayers[HitClient] == nullptr || !Server()->ClientIngame(HitClient) ||
			Server()->IsSixup(HitClient) || !Server()->ClientSupportsServerMaxClients(HitClient))
			return;
		if(m_aFlow[HitClient] != EClientFlow::SEATED && m_aFlow[HitClient] != EClientFlow::SPECTATOR &&
			m_aFlow[HitClient] != EClientFlow::LOBBY)
			return;
		char aHitEn[192], aHitZh[192];
		str_format(aHitEn, sizeof(aHitEn), "%s threw %s at you", pBotName, pItemEn);
		str_format(aHitZh, sizeof(aHitZh), "%s 向你扔了%s", pBotName, pItemZh);
		GameServer()->SendBroadcast(LanguageFor(HitClient) == ELanguage::ZH ? aHitZh : aHitEn, HitClient, true);
		QueueSystemWhisper(HitClient, aHitEn, aHitZh);
	};

	if(Event.m_TargetKind == EItemTargetKind::SEAT)
	{
		const int ToSeat = Event.m_TargetSeat;
		if(ToSeat < 0 || ToSeat >= m_Session.SeatCount() || ToSeat == Event.m_BotSeat)
			return;
		const bool Occupied = m_Session.ClientInSeat(ToSeat) >= 0 || m_Session.IsBot(ToSeat) || m_Session.IsHandoff(ToSeat);
		if(!Occupied)
			return;
		doudizhu::CItemProjectileImpact Evicted;
		if(m_ItemProjectiles.Spawn(ItemIndex, Event.m_BotSeat, -1, ToSeat, -1, NowTick, &Evicted))
			ItemImpact(Evicted.m_FromSeat, Evicted.m_FromSpectatorSlot, Evicted.m_ToSeat, Evicted.m_ToSpectatorSlot);

		const int SeatClient = m_Session.ClientInSeat(ToSeat);
		const int HitClient = doudizhu::ResolveItemTargetClientId(ToSeat, -1, SeatClient,
			m_Session.IsBot(ToSeat), m_Session.IsHandoff(ToSeat), m_Session.Seat(ToSeat).m_Connected);
		if(HitClient >= 0)
		{
			NotifyHitHuman(HitClient);
		}
		else if(IsPureBotSeat(ToSeat))
		{
			m_BotSocial.OnBotHitByItem(ToSeat, BotLevelForSeat(ToSeat), Event.m_Item,
				EItemTargetKind::SEAT, Event.m_BotSeat, -1, -1, true, NowTick);
		}
		log_info("doudizhu", "bot item thrown; bot_seat=%d level=%s item=%s target_seat=%d",
			Event.m_BotSeat, doudizhu::BotLevelName(BotLevelForSeat(Event.m_BotSeat)), pItemEn, ToSeat);
		return;
	}

	if(Event.m_TargetKind == EItemTargetKind::SPECTATOR && Event.m_TargetClientId >= 0)
	{
		int ToSlot = -1;
		for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
		{
			if(m_ProjectionInput.m_aSpectators[Index].m_ClientId == Event.m_TargetClientId)
			{
				ToSlot = Index;
				break;
			}
		}
		if(ToSlot < 0)
			return;
		doudizhu::CItemProjectileImpact Evicted;
		if(m_ItemProjectiles.Spawn(ItemIndex, Event.m_BotSeat, -1, -1, ToSlot, NowTick, &Evicted))
			ItemImpact(Evicted.m_FromSeat, Evicted.m_FromSpectatorSlot, Evicted.m_ToSeat, Evicted.m_ToSpectatorSlot);
		NotifyHitHuman(Event.m_TargetClientId);
		log_info("doudizhu", "bot item thrown; bot_seat=%d level=%s item=%s target_client=%d",
			Event.m_BotSeat, doudizhu::BotLevelName(BotLevelForSeat(Event.m_BotSeat)), pItemEn, Event.m_TargetClientId);
	}
}

void CGameControllerDouDizhu::UpdateBotSocial()
{
	if(Config()->m_SvDdzTestAuto)
		return;

	const int NowTick = Server()->Tick();
	const int SeatCount = m_Session.SeatCount();

	if(m_Session.State() == ESessionState::LOBBY)
	{
		if(m_SocialActionCount > 0 || m_SocialSettleHandled || m_BotSocial.PendingCount() > 0)
		{
			m_SocialActionCount = 0;
			m_SocialSettleHandled = false;
			m_BotSocial.ResetHand(static_cast<uint64_t>(NowTick) ^ 0x4C4F424259ULL);
		}
		return;
	}

	const std::vector<doudizhu::CActionRecord> &History = m_Session.ActionHistory();
	const int HistorySize = static_cast<int>(History.size());
	if(m_Session.HandIndex() != m_SocialHandIndex || HistorySize < m_SocialActionCount)
	{
		m_SocialHandIndex = m_Session.HandIndex();
		m_SocialActionCount = 0;
		m_SocialSettleHandled = false;
		const uint64_t HandSeed = (static_cast<uint64_t>(m_SocialHandIndex + 1) * 0x9E3779B97F4A7C15ULL) ^
			static_cast<uint64_t>(NowTick);
		m_BotSocial.ResetHand(HandSeed);
	}

	bool aIsPureBot[MAX_SEATS] = {};
	EBotLevel aLevels[MAX_SEATS] = {};
	bool AnyPureBot = false;
	for(int Seat = 0; Seat < SeatCount && Seat < MAX_SEATS; Seat++)
	{
		aIsPureBot[Seat] = IsPureBotSeat(Seat);
		aLevels[Seat] = BotLevelForSeat(Seat);
		if(aIsPureBot[Seat])
			AnyPureBot = true;
	}

	if(AnyPureBot && m_SocialActionCount < HistorySize)
	{
		doudizhu::CBotObservation aBotObs[MAX_SEATS];
		for(int Seat = 0; Seat < SeatCount && Seat < MAX_SEATS; Seat++)
		{
			if(aIsPureBot[Seat])
				aBotObs[Seat] = BuildBotObservation(Seat);
		}
		std::shared_ptr<const doudizhu::CBotNeuralModel> pModel = doudizhu::GetGlobalExpertModel();
		for(int Index = m_SocialActionCount; Index < HistorySize; Index++)
		{
			m_BotSocial.OnActionObserved(History[Index], aBotObs, aIsPureBot, aLevels, SeatCount,
				NowTick, pModel.get());
		}
	}
	m_SocialActionCount = HistorySize;

	if(AnyPureBot && !m_SocialSettleHandled && m_Session.State() == ESessionState::SETTLING &&
		m_Session.SettleResult().m_Valid)
	{
		m_BotSocial.OnHandSettled(m_Session.SettleResult(), aIsPureBot, aLevels, SeatCount, NowTick);
		m_SocialSettleHandled = true;
	}

	std::vector<doudizhu::CBotSocialEvent> vEvents;
	m_BotSocial.DrainDueEvents(NowTick, vEvents);
	for(const doudizhu::CBotSocialEvent &Event : vEvents)
	{
		if(!IsPureBotSeat(Event.m_BotSeat))
			continue;
		if(Event.m_Kind == doudizhu::EBotSocialEventKind::EMOTICON)
			EmitBotEmoticon(Event.m_BotSeat, Event.m_Emoticon);
		else if(Event.m_Kind == doudizhu::EBotSocialEventKind::THROW_ITEM)
			DispatchBotSocialThrow(Event, NowTick);
	}
}

// The eye emote the projection shows per seat, matching what the stock client
// draws on a real character: the seat holder's character determines it (so
// /emote and the emotional reaction to a bubble emote propagate), pure AI and
// handoff seats read their social reaction eye emote, and empty seats stay
// neutral.
void CGameControllerDouDizhu::UpdateSeatEmotes()
{
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_aSeatEmotes[Seat] = EMOTE_NORMAL;
		if(Seat >= m_Session.SeatCount())
			continue;
		if(IsPureBotSeat(Seat))
		{
			m_aSeatEmotes[Seat] = m_BotSocial.EyeEmote(Seat, Server()->Tick());
			continue;
		}
		const int ClientId = m_Session.ClientInSeat(Seat);
		if(ClientId < 0 || ClientId >= MAX_CLIENTS)
			continue;
		CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId];
		if(pPlayer == nullptr)
			continue;
		CCharacter *pCharacter = pPlayer->GetCharacter();
		if(pCharacter != nullptr)
			m_aSeatEmotes[Seat] = pCharacter->DetermineEyeEmote();
	}
}

void CGameControllerDouDizhu::RefreshSeatIdentity(int Seat)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	doudizhu::CVisualIdentity Identity;
	// A server driven seat is decided first. `SetBot` clears the client id, and a
	// handoff keeps `IsHandoff` even while the old client is still connected,
	// so checking the client first would keep showing the human who left. The
	// seat has to read as the AI that actually plays it, in the table as well as
	// in the lobby thumbnail.
	if(m_Session.IsBot(Seat) || m_Session.IsHandoff(Seat))
	{
		m_aSeatIdentity[Seat] = doudizhu::ServerDrivenIdentity(Seat, BotLevelForSeat(Seat));
		return;
	}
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
	// A seat nobody holds and nobody drives reads as a free chair: a neutral skin
	// and no name. Keeping a former owner's identity here is what made a released
	// seat look occupied in the lobby.
	Identity.m_Valid = false;
	str_copy(Identity.m_aSkin, "default", sizeof(Identity.m_aSkin));
	m_aSeatIdentity[Seat] = Identity;
}

// Releases a seat that a client leaves outside a hand. The seat keeps its number
// and its score, so the table stays readable, but it loses its cards and its
// readiness: the next hand cannot start with a stale ready flag.
void CGameControllerDouDizhu::ReleaseSeatToLobby(int ClientId, int Seat)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	// The seat is cleared first and the identity is refreshed afterwards: the
	// refresh reads the seat, so doing it in the other order would write the
	// identity of a seat that no longer exists back into it.
	m_Session.ClearSeat(Seat);
	m_Session.SetBot(Seat, false);
	m_aSeatIsBot[Seat] = false;
	m_aSeatDelegate[Seat] = false;
	m_aSeatDrivenDisplay[Seat] = false;
	m_BotSocial.ClearSeat(Seat);
	// Keep m_aBotChoice[Seat]: hand ends and human departures must not reset the
	// persistent lobby AI/human toggle back to default.
	m_aLookTargetSeat[Seat] = -1;
	m_aLookTarget[Seat] = {};
	ClearSelection(Seat);
	RefreshSeatIdentity(Seat);
	// The countdown belongs to the seat, not to the client that is leaving it.
	CancelAutoReady(Seat);
	if(ClientId >= 0 && ClientId < MAX_CLIENTS)
	{
		EndDrag(ClientId);
		m_aFireHeld[ClientId] = false;
		// The raw input is kept as it was: clearing it would turn whatever the
		// client is still holding into a fresh counter edge. The gate drops that
		// gesture until one release has been seen, so settlement cannot join.
		m_aInputClickGate[ClientId].RequireRelease();
		m_aInputHoldGate[ClientId].RequireRelease();
		Teams().SetForceCharacterTeam(ClientId, TEAM_FLOCK);
	}
	log_info("doudizhu", "seat released; seat=%d client_id=%d", Seat, ClientId);
}

// Completes the controller side release for any seat whose session side handoff
// ended when the hand returned to LOBBY (after SETTLING or after the redeal cap).
// EndHandToLobby and ResetToLobby already dropped m_Handoff and the temporary
// m_Bot flag; running ReleaseSeatToLobby(-1, Seat) syncs m_aSeatIsBot
// and the display identity (preserving m_aBotChoice) before FillBots runs.
void CGameControllerDouDizhu::SyncReleasedHandoffSeats()
{
	if(m_Session.State() != ESessionState::LOBBY)
		return;
	for(int Seat = 0; Seat < m_Session.SeatCount(); Seat++)
	{
		if(m_aSeatIsBot[Seat] && !m_Session.IsBot(Seat))
			ReleaseSeatToLobby(-1, Seat);
	}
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
	if(ClientId >= 0 && ClientId < MAX_CLIENTS)
		ClearVictoryTrail(ClientId);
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
	CancelAutoReady(Seat);
	m_Session.HandOffSeat(Seat);
	m_aSeatDelegate[Seat] = false;
	m_aSeatDrivenDisplay[Seat] = true;
	m_aSeatIsBot[Seat] = true;
	m_BotSocial.ClearSeat(Seat);
	// Keep m_aBotChoice[Seat]: the handoff is temporary and must not overwrite
	// the persistent lobby AI/human toggle.
	// The seat was played by a human until now, so it never had a level. It gets
	// one here, from the same config a bot seat would read, and keeps it for the
	// rest of the hand. Reaching this point means a hand is running, because a
	// lobby seat takes the ReleaseSeatToLobby path above.
	m_aBotLevel[Seat] = ResolveBotLevel(Seat);
	// The seat now belongs to the server, so its display identity is replaced as
	// well. The client is still connected at this point, and its name is what the
	// seat showed until now; refreshing before the bot flag was set would keep
	// that name on an AI seat.
	RefreshSeatIdentity(Seat);
	log_info("doudizhu", "handoff identity; seat=%d name=%s skin=%s", Seat,
		m_aSeatIdentity[Seat].m_aName, m_aSeatIdentity[Seat].m_aSkin);
	log_info("doudizhu", "bot handoff; seat=%d client_id=%d level=%s", Seat, ClientId, doudizhu::BotLevelName(m_aBotLevel[Seat]));
	m_aLookTargetSeat[Seat] = -1;
	m_aLookTarget[Seat] = {};
	ClearSelection(Seat);
	// The seat is a new turn owner, so a think window of the previous owner and a
	// rejected action retry both belong to a seat that no longer exists.
	m_BotThink.Reset();
	m_BotRetryTick = -1;
	if(ClientId >= 0 && ClientId < MAX_CLIENTS)
	{
		EndDrag(ClientId);
		m_aFireHeld[ClientId] = false;
		m_aInputClickGate[ClientId].RequireRelease();
		m_aInputHoldGate[ClientId].RequireRelease();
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

// The unstuck action of the vote menu. It puts one connection back to the state a
// fresh connection has: no seat, no half finished room, no held button and no
// cached gesture. Only that connection is touched, and nothing that belongs to a
// hand is: a seat that was held during a hand is handed to the server like any
// other departure, so the running hand and its beans stay with the names that
// earned them, and no settlement is submitted twice.
void CGameControllerDouDizhu::ResetClientFlow(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId];
	if(pPlayer == nullptr)
		return;

	ClearVictoryTrail(ClientId);

	// A seat goes through the ordinary exit: released in the lobby, finished by
	// the server during a hand. Doing it here keeps the bean ownership rule in one
	// place, because HandOffSeat is what marks the handoff.
	const int Seat = m_Session.SeatOfClient(ClientId);
	if(Seat >= 0)
		HandOffSeat(ClientId, Seat);
	m_aItemWheel[ClientId].Clear();
	m_ItemProjectiles.ClearViewer(ClientId);
	m_aItemPending[ClientId] = false;

	// The rooms belong to the connection. Clearing the resource room is what makes
	// the next tick put the client back at the start of the flow.
	m_ResourceRoom.Clear(ClientId);
	m_VerificationRoom.Clear(ClientId);

	// A gesture and an input edge from before the reset must not fire on the first
	// frame after it. The gates are reset and armed to require a release, so a
	// button that is still held down does not count as a new press.
	EndDrag(ClientId);
	m_aFireHeld[ClientId] = false;
	m_aUiFocusHeld[ClientId] = false;
	m_aLastInput[ClientId] = {};
	RebaseRoomFireFilter(ClientId);
	m_aLastLoggedAfk[ClientId] = -1;
	m_aInputClickGate[ClientId].Reset();
	m_aInputHoldGate[ClientId].Reset();
	m_aInputClickGate[ClientId].RequireRelease();
	m_aInputHoldGate[ClientId].RequireRelease();

	// Acceptance scaffolding and spectator routing state of this connection.
	m_aTestLobbyCooldown[ClientId] = 0;
	m_aTestLobbyStep[ClientId] = 0;
	m_aTestLobbySeen[ClientId] = 0;
	m_aTestVerificationRound[ClientId] = 0;
	m_aTestVerificationPickCount[ClientId] = 0;
	m_aTestVerificationStep[ClientId] = 0;
	m_aTestVerificationAnswered[ClientId] = 0;
	m_aTestVerificationWrongDone[ClientId] = false;
	m_aTestVerificationLastTick[ClientId] = 0;
	for(int Pick = 0; Pick < doudizhu::VERIFICATION_CODE_LENGTH; Pick++)
		m_aTestVerificationPicks[ClientId][Pick] = 0;
	m_aTestHandoffDone[ClientId] = false;
	m_aTestHandoffStep[ClientId] = 0;
	m_aTestHandoffCooldown[ClientId] = 0;
	m_aTestSpectatorActionDone[ClientId] = false;
	m_aTestSpectatorActionStep[ClientId] = 0;
	m_aTestSpectatorActionCooldown[ClientId] = 0;
	m_aSpectatorJumpTick[ClientId] = 0;
	m_aEmoticonRoutes[ClientId].Clear();
	m_aSpectateReturn[ClientId] = doudizhu::ERegion::LOBBY;

	// Chat stand-ins of the previous view: a bubble that a receiver still holds is
	// keyed to an identity this client is about to lose.
	for(int Head = 0; Head < CVisualId::CHAT_HEADS; Head++)
	{
		m_aChatHeadId[ClientId][Head] = -1;
		m_aChatHeadTick[ClientId][Head] = -1;
		m_aChatHeadSequence[ClientId][Head] = -1;
	}
	for(int Index = 0; Index < MAX_QUEUED_CHATS; Index++)
	{
		m_aQueuedChat[Index].m_aPending[ClientId] = false;
		m_aQueuedChat[Index].m_aSent[ClientId] = true;
	}

	// Player state that outlives a respawn. The AFK mark of the stock join path is
	// cleared like on a fresh connection; the emote override and the cached target
	// of the previous view are dropped, so the tee starts from its default pose and
	// its first input is a real one.
	pPlayer->SetInitialAfk(false);
	pPlayer->OverrideDefaultEmote(EMOTE_NORMAL, Server()->Tick());
	pPlayer->m_LastTargetInit = false;
	*pPlayer->m_pLastTarget = CNetObj_PlayerInput({0});

	// The flow goes back to the start of the chain. Without the resource room there
	// is nothing to load, so the lobby is the entry point, exactly as on connect.
	pPlayer->SetTeam(TEAM_RED, false);
	Teams().SetForceCharacterTeam(ClientId, TEAM_SUPER);
	m_aNextLanguageBroadcastTick[ClientId] = 0;
	if(!m_aLanguageChosen[ClientId])
	{
		SetFlow(ClientId, EClientFlow::LANGUAGE);
		PlaceCharacter(ClientId);
		SendLanguageBroadcast(ClientId);
	}
	else if(Config()->m_SvDdzResourceRoom)
	{
		SetFlow(ClientId, EClientFlow::RESOURCE);
		PlaceCharacter(ClientId);
		// The same guidance a fresh connection gets, in the language this player chose.
		SayLang(ClientId, "doudizhu: click LOAD to fetch every table resource, then VERIFY to answer the card code.",
			"斗地主：点「加载」加载全部桌面资源，再点「验证」回答验证码。");
	}
	else
	{
		m_ResourceRoom.ForceReady(ClientId);
		SetFlow(ClientId, EClientFlow::LOBBY);
		PlaceCharacter(ClientId);
	}

	// The language itself and the bean total are deliberately kept.
	SayBeansIntro(ClientId);
	QueueSystemWhisper(ClientId, "You are back at the start. Nothing was lost.",
		"已恢复到初始状态，积分与语言保持不变。");
	log_info("doudizhu", "client reset; client_id=%d seat=%d resource_room=%d", ClientId, Seat,
		Config()->m_SvDdzResourceRoom ? 1 : 0);
}

// Starts the countdown of a seat a human just took. The first announcement is the
// longest one, so a player who looks at the table right after sitting down knows
// the hand can start without them. The countdown belongs to the seat, not to the
// client: a seat that is released or handed to the server loses it.
void CGameControllerDouDizhu::StartAutoReady(int Seat)
{
	if(Seat < 0 || Seat >= m_Session.SeatCount())
		return;
	const int ClientId = m_Session.ClientInSeat(Seat);
	if(ClientId < 0 || m_Session.IsBot(Seat) || m_Session.IsHandoff(Seat))
		return;
	if(m_Session.State() != ESessionState::LOBBY)
		return;
	m_aReadyStartTick[Seat] = Server()->Tick();
	m_aReadyReminder[Seat] = 0;
	// The timetable starts with "30 seconds remaining", so the first line is sent
	// here rather than on the next tick: a player who joins and leaves within one
	// tick would otherwise never see it.
	QueueSystemWhisper(ClientId, "The table will ready you in 30 seconds. Click Ready to start now.",
		"30 秒后将自动准备。点击 Ready 可立即开始。");
	m_aReadyReminder[Seat] = 1;
	log_info("doudizhu", "auto ready start; seat=%d client_id=%d", Seat, ClientId);
}

void CGameControllerDouDizhu::CancelAutoReady(int Seat)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	m_aReadyStartTick[Seat] = -1;
	m_aReadyReminder[Seat] = 0;
}

// Drives the countdown of every seat. A seat that left the lobby, lost its client
// or became ready by hand drops its countdown; a seat whose timetable is fully
// spent is made ready through the same session call a button press uses, so the
// hand starts exactly as it would have.
void CGameControllerDouDizhu::TickAutoReady()
{
	const int TickSpeed = Server()->TickSpeed() > 0 ? Server()->TickSpeed() : 1;
	for(int Seat = 0; Seat < m_Session.SeatCount(); Seat++)
	{
		if(m_aReadyStartTick[Seat] < 0)
			continue;
		const int ClientId = m_Session.ClientInSeat(Seat);
		if(m_Session.State() != ESessionState::LOBBY || ClientId < 0 || m_Session.IsBot(Seat) ||
			m_Session.IsHandoff(Seat) || GameServer()->m_apPlayers[ClientId] == nullptr || m_Session.Seat(Seat).m_Ready)
		{
			CancelAutoReady(Seat);
			continue;
		}

		const int Elapsed = (Server()->Tick() - m_aReadyStartTick[Seat]) / TickSpeed;
		// Several reminders can fall into one tick when the server stalls. Each
		// one is still sent, and the index advances past all of them, so no line is
		// repeated and none is skipped.
		while(m_aReadyReminder[Seat] < READY_REMINDER_COUNT &&
			Elapsed >= ReadyReminderElapsed(m_aReadyReminder[Seat]))
		{
			const int Remaining = ReadyReminderRemaining(m_aReadyReminder[Seat]);
			char aEnglish[128];
			char aChinese[128];
			str_format(aEnglish, sizeof(aEnglish), "The table will ready you in %d seconds. Click Ready to start now.", Remaining);
			str_format(aChinese, sizeof(aChinese), "%d 秒后将自动准备。点击 Ready 可立即开始。", Remaining);
			QueueSystemWhisper(ClientId, aEnglish, aChinese);
			log_info("doudizhu", "auto ready reminder; seat=%d client_id=%d remaining=%d", Seat, ClientId, Remaining);
			m_aReadyReminder[Seat]++;
		}

		if(Elapsed < READY_COUNTDOWN_SECONDS)
			continue;
		char aError[128] = "";
		if(m_Session.Ready(Seat, aError, sizeof(aError)))
		{
			AnnounceReady(Seat, false);
			log_info("doudizhu", "auto ready; seat=%d client_id=%d state=%s", Seat, ClientId,
				SessionStateName(m_Session.State()));
		}
		else
			log_error("doudizhu", "auto ready rejected; seat=%d client_id=%d error=%s", Seat, ClientId, aError);
		CancelAutoReady(Seat);
	}
}

// The single exit from a seat. During a hand the cards belong to the running
// hand, so the seat is handed to the server and the hand continues; in the
// lobby there is nothing to finish and the seat is released. Both cases return
// the client to the lobby through MoveClientToLobby, so a click on the table's
// LEAVE button and the kill key cannot drift apart.
void CGameControllerDouDizhu::LeaveSeat(int ClientId, int Seat)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	const bool RunningHand = m_Session.State() != ESessionState::LOBBY;
	EmitSeatEffect(Seat, ClientId, 1);
	HandOffSeat(ClientId, Seat);
	MoveClientToLobby(ClientId);
	if(RunningHand)
		SayLang(ClientId, "doudizhu: you left the seat. The server finishes this hand for you.",
			"斗地主：已离开座位，本局由服务器代打。");
	else
		SayLang(ClientId, "doudizhu: you left the seat.", "斗地主：已离开座位。");
	PlayMapSound(ClientId, doudizhu::ESound::SEAT_LEAVE);
	log_info("doudizhu", "seat leave; client_id=%d seat=%d state=%s", ClientId, Seat, SessionStateName(m_Session.State()));
}

// Confirms the room's JOIN button. It only changes the view: the lobby's own
// JOIN takes a seat, and the two must not be merged, because the first one
// exists before the player has seen the lobby table at all.
void CGameControllerDouDizhu::ConfirmLobbyEntry(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(IsSeatedClient(ClientId))
		return;
	// The resource phase already moved the client to VERIFYING when it pressed
	// VERIFY. Only a client that answered the code may confirm the lobby entry,
	// so a READY client that never opened the code room is refused here.
	if(!m_ResourceRoom.ConfirmLobbyEntry(ClientId))
	{
		log_info("doudizhu", "lobby entry refused, card code not answered; client_id=%d", ClientId);
		return;
	}
	m_VerificationRoom.Clear(ClientId);
	MoveClientToLobby(ClientId);
	SayLang(ClientId, "doudizhu: lobby entered. Click JOIN for a seat, or SPECTATE to watch.",
		"斗地主：已进入大厅。点「加入」入座，或点「旁观」观看。");
	log_info("doudizhu", "lobby entry confirmed; client_id=%d", ClientId);
}

bool CGameControllerDouDizhu::BeginVerificationChallenge(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	// The seed is drawn from the operating system and handed to the room's own
	// stream. The deal stream of CTableSession is never read or advanced here, so
	// a client that retries the code cannot influence a hand.
	uint64_t aSeed[2] = {};
	secure_random_fill(aSeed, sizeof(aSeed));
	if(!m_VerificationRoom.Begin(ClientId, aSeed))
	{
		log_error("doudizhu", "verification challenge failed; client_id=%d", ClientId);
		return false;
	}
	log_info("doudizhu", "verification challenge; client_id=%d round=%d candidates=%d code=%d", ClientId,
		m_VerificationRoom.Challenge(ClientId).m_Round, doudizhu::VERIFICATION_CANDIDATE_COUNT, doudizhu::VERIFICATION_CODE_LENGTH);
	return true;
}

void CGameControllerDouDizhu::StartVerification(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(IsSeatedClient(ClientId))
		return;
	if(Config()->m_SvDdzResourceRoom && m_ResourceRoom.Phase(ClientId) != doudizhu::EResourcePhase::READY)
		return;
	// Without the resource room there is nothing to verify: the client went
	// straight to the lobby on connect and has no VERIFY button.
	if(!Config()->m_SvDdzResourceRoom)
		return;
	// The challenge and the phase are changed together: a client without a code
	// must never be left in a room that offers CONFIRM but has nothing to compare.
	if(!BeginVerificationChallenge(ClientId))
		return;
	if(!m_ResourceRoom.StartVerification(ClientId))
	{
		m_VerificationRoom.Clear(ClientId);
		return;
	}
	SetFlow(ClientId, EClientFlow::VERIFICATION);
	PlaceCharacter(ClientId);
	SayLang(ClientId, "doudizhu: click the four cards of the code above the table in order, then CONFIRM.",
		"斗地主：按顺序点击桌面上方的四张验证码卡牌，再点「确认」。");
	PlayMapSound(ClientId, doudizhu::ESound::UI_CLICK);
	log_info("doudizhu", "verification enter; client_id=%d flow=%d region=%s", ClientId, static_cast<int>(m_aFlow[ClientId]),
		doudizhu::RegionName(m_aRegion[ClientId]));
}

void CGameControllerDouDizhu::SubmitVerification(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(m_aFlow[ClientId] != EClientFlow::VERIFICATION && !m_ResourceRoom.IsVerifying(ClientId))
		return;
	const doudizhu::CVerificationRoom::ESubmitResult Result = m_VerificationRoom.Submit(ClientId);
	switch(Result)
	{
	case doudizhu::CVerificationRoom::ESubmitResult::CORRECT:
		log_info("doudizhu", "verification accepted; client_id=%d round=%d", ClientId,
			m_VerificationRoom.Challenge(ClientId).m_Round);
		SayLang(ClientId, "doudizhu: verification passed.", "斗地主：验证成功。");
		PlayMapSound(ClientId, doudizhu::ESound::ROOM_READY);
		// Only the accepted answer opens the lobby. ConfirmLobbyEntry also clears
		// the challenge and moves the character, so this is the one exit.
		ConfirmLobbyEntry(ClientId);
		break;
	case doudizhu::CVerificationRoom::ESubmitResult::WRONG:
		log_info("doudizhu", "verification rejected; client_id=%d round=%d", ClientId,
			m_VerificationRoom.Challenge(ClientId).m_Round);
		SayLang(ClientId, "doudizhu: wrong code. The cards were reshuffled, pick again.",
			"斗地主：验证码错误，已重新洗牌，请重新选择。");
		PlayMapSound(ClientId, doudizhu::ESound::UI_INVALID);
		break;
	case doudizhu::CVerificationRoom::ESubmitResult::REJECTED:
	default:
		PlayMapSound(ClientId, doudizhu::ESound::UI_INVALID);
		log_info("doudizhu", "verification submit rejected; client_id=%d", ClientId);
		break;
	}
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
	SayLang(ClientId, "doudizhu: spectating. Click LEAVE to return to the lobby.",
		"斗地主：旁观中。点「离开」返回大厅。");
	PlayMapSound(ClientId, doudizhu::ESound::UI_CLICK);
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
	SayLang(ClientId, "doudizhu: loading table resources, the list fills up one entry at a time.",
		"斗地主：正在加载桌面资源，列表会逐项出现。");
	PlayMapSound(ClientId, doudizhu::ESound::UI_CLICK);
	log_info("doudizhu", "resource load start; client_id=%d", ClientId);
	if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
		log_info("doudizhu-test", "resource load start; client_id=%d tick=%d", ClientId, Server()->Tick());
}

void CGameControllerDouDizhu::SendSkinReminder(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	if(!Config()->m_SvDdzResourceRoom)
		return;
	// Only a real connection of the current protocol can be helped. A sixup
	// client is told at connect time that this table needs the 0.6 client, and a
	// client without 128 player support is watching rather than loading; neither
	// should get a skin address it cannot use in the projected flow.
	if(GameServer()->m_apPlayers[ClientId] == nullptr)
		return;
	if(Server()->IsSixup(ClientId))
		return;
	if(!Server()->ClientSupportsServerMaxClients(ClientId))
		return;
	if(!m_aLanguageChosen[ClientId] || m_aFlow[ClientId] != EClientFlow::RESOURCE)
		return;
	if(!m_ResourceRoom.ShouldSendSkinReminder(ClientId, Server()->Tick(), Server()->TickSpeed()))
		return;

	const doudizhu::CSkinDownloadUrls Urls = doudizhu::ResolveSkinDownloadUrls(
		Config()->m_SvDdzSkinDownloadUrl, Config()->m_SvDdzSkinCommunityDownloadUrl);
	if(Urls.m_HasBase || Urls.m_HasCommunity)
	{
		// The client concatenates the configured base and the file name directly.
		// With `cl_download_community_skins 1` it looks up every skin under the
		// community base, the plain ones included, so both addresses are given
		// when the deployment configured them. Each base is used as configured;
		// only a missing trailing slash is added, because the client would
		// otherwise glue the file name onto the last path segment.
		//
		// The addresses are never baked into the binary: they are deployment
		// decisions and these lines are the only place they reach a client.
		//
		// Separate messages: the localized instruction, then one message per
		// base. A client that reads community skins only follows the community
		// line, so both are needed. They go through the private message channel
		// of the "system" author, which is what the client shows most prominently
		// and what the connection instructions refer to.
		QueueSystemWhisper(ClientId,
			Urls.m_HasBase && Urls.m_HasCommunity ?
				"Dou Dizhu skins: press F1, then enter the two configurations below." :
				"Dou Dizhu skins: press F1, then enter the configuration below.",
			Urls.m_HasBase && Urls.m_HasCommunity ?
				"斗地主皮肤：按 F1 后依次输入下面两条配置。" :
				"斗地主皮肤：按 F1 后输入下面这条配置。");
		if(Urls.m_HasBase)
		{
			char aPlain[512];
			str_format(aPlain, sizeof(aPlain), "cl_skin_download_url %s", Urls.m_aBase);
			// A command line is copied verbatim in both languages: translating it
			// would change the text the player has to type.
			QueueSystemWhisper(ClientId, aPlain, aPlain);
		}
		if(Urls.m_HasCommunity)
		{
			char aCommunityLine[512];
			str_format(aCommunityLine, sizeof(aCommunityLine), "cl_skin_community_download_url %s", Urls.m_aCommunity);
			QueueSystemWhisper(ClientId, aCommunityLine, aCommunityLine);
		}
	}
	else
	{
		// No format argument here, so this is a plain copy rather than
		// `str_format`, which asserts when it has nothing to substitute.
		QueueSystemWhisper(ClientId,
			"Dou Dizhu skins: this server configured neither sv_ddz_skin_download_url nor sv_ddz_skin_community_download_url.",
			"斗地主皮肤：服务器未配置 sv_ddz_skin_download_url，也未配置 sv_ddz_skin_community_download_url。");
	}
	log_info("doudizhu", "skin reminder; client_id=%d configured=%d community_configured=%d tick=%d", ClientId,
		Urls.m_HasBase ? 1 : 0, Urls.m_HasCommunity ? 1 : 0, Server()->Tick());
}

// True when the table is still in its lobby and a seat is joinable, which is
// exactly the condition under which a client is allowed to take a seat. A hand
// in progress must not be joinable: taking a seat mid hand would move cards
// between players.
//
// Both an empty chair and an ordinary bot seat are joinable in the lobby so a
// human can always replace a bot without toggling it off first; only a handed
// off seat that still carries a running hand is excluded, and that flag clears
// as soon as the hand returns to LOBBY.
bool CGameControllerDouDizhu::CanJoinTable() const
{
	return m_Session.PickJoinableSeat() >= 0;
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
	if(m_Session.IsHandoff(TargetSeat))
		return;

	const bool EnableBot = !m_Session.IsBot(TargetSeat);
	m_Session.SetBot(TargetSeat, EnableBot);
	m_aSeatIsBot[TargetSeat] = EnableBot;
	m_aBotChoice[TargetSeat] = EnableBot ? 1 : 0;
	m_BotSocial.ClearSeat(TargetSeat);
	// The level is pinned when the seat becomes a bot, so a config change cannot
	// switch the search under a running hand.
	if(EnableBot)
		m_aBotLevel[TargetSeat] = ResolveBotLevel(TargetSeat);
	m_aLookTargetSeat[TargetSeat] = -1;
	m_aLookTarget[TargetSeat] = {};
	ClearSelection(TargetSeat);
	// The switched seat is a new turn owner, so any pending think window of the
	// previous owner is void.
	m_BotThink.Reset();
	m_BotRetryTick = -1;
	RefreshSeatIdentity(TargetSeat);
	if(EnableBot)
		AnnounceReady(TargetSeat, true);
	log_info("doudizhu", "bot toggle; seat=%d bot=%d level=%s client_id=%d state=%s", TargetSeat, EnableBot ? 1 : 0,
		doudizhu::BotLevelName(m_aBotLevel[TargetSeat]), ViewerSeat >= 0 ? m_Session.ClientInSeat(ViewerSeat) : -1,
		SessionStateName(m_Session.State()));
}

bool CGameControllerDouDizhu::TryPressButton(int Seat, const vec2 &ViewerRelativeTarget)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return false;
	if(m_aSeatDelegate[Seat])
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
	{
		Applied = m_Session.Ready(Seat, aError, sizeof(aError));
		// A manual press owns the seat from now on: the automatic countdown must
		// not announce a wait that is over.
		if(Applied)
		{
			CancelAutoReady(Seat);
			AnnounceReady(Seat, false);
			PlayMapSound(m_Session.ClientInSeat(Seat), doudizhu::ESound::SEAT_JOIN);
		}
	}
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
	else if(str_comp(pLabel, "Hint") == 0)
	{
		// A hint only changes the selection, so it has no session result to
		// report. Its own messages cover both the empty and the leading case.
		ApplyHint(Seat);
		return true;
	}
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

// Replaces the selection with one play that can follow the previous one. A player
// who leads has every card available and no single suggestion is better than
// another, so the hint is only about the follow up case. The choice is uniform
// over the legal plays, and the play itself is mapped back to hand indices before
// it is shown, so the selection is exactly the cards of that play.
void CGameControllerDouDizhu::ApplyHint(int Seat)
{
	if(Seat < 0 || Seat >= MAX_SEATS)
		return;
	const int ClientId = m_Session.ClientInSeat(Seat);
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	// The button only exists for the seat that is to act, but the projection is
	// rebuilt from the session, so the check is repeated here rather than trusted.
	if(m_Session.State() != ESessionState::PLAYING || m_Session.ActingSeat() != Seat)
		return;
	if(m_Session.IsRoundOpen())
	{
		SayLang(ClientId, "doudizhu: you lead this round, so there is nothing to follow. Pick any cards.",
			"斗地主：本轮由你领出，只需任意选牌，没有提示。");
		PlayMapSound(ClientId, doudizhu::ESound::UI_INVALID);
		return;
	}

	const CCardList &Hand = m_Session.Seat(Seat).m_Hand;
	const std::vector<CPlay> Responses = LegalResponses(Hand, m_Session.LastPlay());
	if(Responses.empty())
	{
		// Clearing the selection would be wrong here: the player may still want to
		// press Pass with nothing selected, and an empty selection is already that.
		SayLang(ClientId, "doudizhu: no card can beat the last play. Pass is the only move.",
			"斗地主：没有能压过上家的牌，只能 Pass。");
		PlayMapSound(ClientId, doudizhu::ESound::UI_INVALID);
		return;
	}

	const CPlay &Choice = Responses[secure_rand_below(static_cast<int>(Responses.size()))];
	bool aSelected[MAX_HAND_CARDS] = {};
	int Count = 0;
	if(!HintSelection(Hand, Choice.m_Cards, aSelected, MAX_HAND_CARDS, &Count))
	{
		// The enumeration and the mapping must agree; a mismatch means one of them
		// is wrong, so it is logged instead of silently selecting nothing.
		log_error("doudizhu", "hint play is not a subset of the hand; seat=%d hand=%d play=%d", Seat,
			static_cast<int>(Hand.size()), static_cast<int>(Choice.m_Cards.size()));
		return;
	}

	// Every previous selection is dropped first, so the marked cards are exactly
	// the play the hint chose, never a mixture with an earlier pick.
	ClearSelection(Seat);
	const int HandSize = std::min(static_cast<int>(Hand.size()), MAX_HAND_CARDS);
	std::copy(aSelected, aSelected + HandSize, m_aSelected[Seat]);
	m_aSelectedCount[Seat] = Count;
	EndDrag(ClientId);

	char aCards[128];
	FormatCards(Choice.m_Cards, aCards, sizeof(aCards));
	char aEnglish[192];
	char aChinese[192];
	str_format(aEnglish, sizeof(aEnglish), "doudizhu: hint selected %s. Click Play to play it.", aCards);
	str_format(aChinese, sizeof(aChinese), "斗地主：提示已选中 %s，点 Play 出牌。", aCards);
	SayLang(ClientId, aEnglish, aChinese);
	PlayMapSound(ClientId, doudizhu::ESound::UI_CLICK);
	log_info("doudizhu", "hint; seat=%d client_id=%d cards=%d combo=%s", Seat, ClientId,
		static_cast<int>(Choice.m_Cards.size()), CombinationName(Choice.m_Combination));
}

void CGameControllerDouDizhu::ApplyInputAction(int Seat, bool Confirm)
{
	if(Seat < 0 || Seat >= MAX_SEATS || !Confirm)
		return;
	if(m_aSeatDelegate[Seat])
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
		if(Applied)
		{
			CancelAutoReady(Seat);
			AnnounceReady(Seat, false);
		}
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
	// The aim vector is a continuous point in the viewer-relative table frame.
	// Mapping it through the seat triangle preserves its interpolation between
	// seats and allows looking outside the table; the zero vector resets to the
	// neutral downward pose.
	if(length(ViewerRelativeTarget) < 0.001f)
	{
		m_aLookTargetSeat[Seat] = -1;
		m_aLookTarget[Seat] = {};
		return;
	}
	m_aLookTargetSeat[Seat] = -1;
	m_aLookTarget[Seat].m_Valid = true;
	m_aLookTarget[Seat].m_X = ViewerRelativeTarget.x;
	m_aLookTarget[Seat].m_Y = ViewerRelativeTarget.y;
}

// Last fire counter the client's character accepted, or the last raw player
// input when no live character exists yet. The room filter is re-based on this
// value so clearing between views never makes CountInput wrap through odd values.
int CGameControllerDouDizhu::CharacterInputFire(int ClientId) const
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return 0;
	CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId];
	if(pPlayer == nullptr)
		return 0;
	const CCharacter *pCharacter = pPlayer->GetCharacter();
	if(pCharacter != nullptr)
		return pCharacter->GetLatestInputFire();
	// Without a live character the next one is constructed from the last raw
	// player input; matching that counter keeps its first filtered packet safe.
	return GameServer()->GetLastPlayerInput(ClientId).m_Fire;
}

void CGameControllerDouDizhu::RebaseRoomFireFilter(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	m_aRoomFireFilter[ClientId].ContinueFrom(CharacterInputFire(ClientId));
}

bool CGameControllerDouDizhu::FilterPlayerInput(int ClientId, CNetObj_PlayerInput *pInput)
{
	if(pInput == nullptr)
		return false;
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	if(GameServer()->m_apPlayers[ClientId] == nullptr)
		return false;

	const CNetObj_PlayerInput Before = *pInput;
	// The two branches differ in movement, jump and the player flags. The cursor
	// (m_TargetX, m_TargetY) is never touched: it is the pointer of every view,
	// not an action, and the hit tests read it from the controller's own copy.
	if(HasUiFocus(pInput->m_PlayerFlags) || !FlowAllowsMovement(m_aFlow[ClientId]))
	{
		// Continue from the fire counter the character already accepted instead
		// of zeroing it: CountInput over the cleared gap d0..0 wraps through
		// every odd value and makes the hammer swing when Tab opens the scoreboard.
		RebaseRoomFireFilter(ClientId);
		NeutralizeFixedViewInput(pInput);
		pInput->m_Fire = m_aRoomFireFilter[ClientId].Value();
	}
	else
	{
		NeutralizeRoomInput(pInput);
		pInput->m_Fire = m_aRoomFireFilter[ClientId].Value();
	}

	return mem_comp(&Before, pInput, sizeof(Before)) != 0;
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
		ClearItemWheel(ClientId);
		if(!m_aUiFocusHeld[ClientId])
		{
			// Keep the gates armed through the whole UI session; the first packet
			// after focus returns only re-bases or waits for a release, so closing
			// chat with Enter cannot press the button under the cursor.
			m_aInputClickGate[ClientId].RequireRelease();
			m_aInputHoldGate[ClientId].RequireRelease();
			m_aUiFocusHeld[ClientId] = true;
		}
		ClearMovementInput(pInput);
		m_aLastInput[ClientId] = *pInput;
		return true;
	}
	m_aUiFocusHeld[ClientId] = false;

	const CNetObj_PlayerInput Previous = m_aLastInput[ClientId];
	// The gates drop a button that is still held from before a view change; the
	// first released packet only ends that gesture and never applies an action.
	m_aInputClickGate[ClientId].Observe(*pInput);
	m_aInputHoldGate[ClientId].Observe(*pInput);
	const bool FirePressed = m_aInputClickGate[ClientId].Pressed(Previous, *pInput);
	const bool JumpPressed = m_aInputHoldGate[ClientId].Pressed(Previous, *pInput);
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
		// The table's own LEAVE is checked first: it is a full exit from the
		// seat, so no card, phase button or AI switch may also act on the same
		// press, and the code below must not keep using a seat that just ended.
		UpdateProjectionInput(Seat);
		if(HitTestTableLeave(m_ProjectionInput, ViewerTarget.x, ViewerTarget.y))
		{
			LeaveSeat(ClientId, Seat);
			ClearItemWheel(ClientId);
			EndDrag(ClientId);
			ClearMovementInput(pInput);
			return true;
		}
		if(HitTestDelegateButton(m_ProjectionInput, ViewerTarget.x, ViewerTarget.y))
		{
			ClearItemWheel(ClientId);
			ToggleSeatDelegate(ClientId);
			EndDrag(ClientId);
			ClearMovementInput(pInput);
			return true;
		}
		if(HandleItemWheelClick(ClientId, ViewerTarget, Server()->Tick()))
		{
			EndDrag(ClientId);
			ClearMovementInput(pInput);
			return true;
		}
		if(m_aSeatDelegate[Seat])
		{
			EndDrag(ClientId);
			ClearMovementInput(pInput);
			return true;
		}

		// The lobby AI switch sits above an empty opponent seat and is a click of
		// its own: it is checked before the phase buttons and before the hand, so
		// a press near an opponent never selects a card instead.
		const int ToggledSeat = HitTestSeatToggle(m_ProjectionInput, Seat, m_Session.SeatCount(), ViewerTarget.x, ViewerTarget.y);
		if(ToggledSeat >= 0)
		{
			ToggleSeatBot(Seat, ToggledSeat);
			PlayMapSound(ClientId, doudizhu::ESound::UI_CLICK);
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
	{
		// The confirm key is read after the click: leave or a phase transition may
		// have ended this seat, and applying an action to it then would touch a
		// seat the client no longer holds.
		if(IsSeatedClient(ClientId) && m_Session.SeatOfClient(ClientId) == Seat && !m_aSeatDelegate[Seat])
			ApplyInputAction(Seat, true);
	}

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
	// The language is a property of the viewer, like the projection client id, so
	// it is set once before any builder reads the shared input. A demo client has
	// no country and reads English.
	m_ProjectionInput.m_Language = LanguageFor(SnappingClient);
	UpdateSeatPoints();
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
	// The seat identities are refreshed before any input is built: a handoff that
	// happens in this tick must reach the table and the lobby thumbnail in the same
	// snapshot, not one snapshot later.
	UpdateSeatIdentities();
	UpdateSeatEmotes();

	CProjection Projection;
	switch(Flow)
	{
	case EClientFlow::LANGUAGE:
		m_ProjectionRegion = doudizhu::ERegion::LANGUAGE;
		UpdateLanguageProjectionInput(SnappingClient);
		m_ProjectionInput.m_ViewerClientId = SnappingClient;
		Projection = BuildLanguageProjection(m_ProjectionInput);
		break;
	case EClientFlow::RESOURCE:
		m_ProjectionRegion = doudizhu::ERegion::RESOURCE;
		UpdateLobbyProjectionInput(ViewerSeat, SnappingClient);
		m_ProjectionInput.m_ViewerClientId = SnappingClient;
		Projection = BuildResourceProjection(m_ProjectionInput);
		break;
	case EClientFlow::VERIFICATION:
		m_ProjectionRegion = doudizhu::ERegion::VERIFICATION;
		UpdateVerificationProjectionInput(SnappingClient);
		m_ProjectionInput.m_ViewerClientId = SnappingClient;
		Projection = BuildVerificationProjection(m_ProjectionInput);
		break;
	case EClientFlow::LOBBY:
		m_ProjectionRegion = doudizhu::ERegion::LOBBY;
		UpdateLobbyProjectionInput(ViewerSeat, SnappingClient);
		m_ProjectionInput.m_ViewerClientId = SnappingClient;
		Projection = BuildLobbyProjection(m_ProjectionInput);
		break;
	case EClientFlow::SPECTATOR:
		m_ProjectionRegion = doudizhu::ERegion::TABLE;
		UpdateSpectatorProjectionInput(SnappingClient);
		ApplyItemWheelToProjectionInput(SnappingClient);
		m_ProjectionInput.m_ViewerClientId = SnappingClient;
		Projection = BuildProjection(m_Session, -1, m_ProjectionInput);
		break;
	case EClientFlow::SEATED:
	default:
		m_ProjectionRegion = doudizhu::ERegion::TABLE;
		UpdateProjectionInput(ViewerSeat);
		ApplyItemWheelToProjectionInput(SnappingClient);
		m_ProjectionInput.m_ViewerClientId = SnappingClient;
		Projection = BuildProjection(m_Session, ViewerSeat, m_ProjectionInput);
		break;
	}

	if(SnappingClient >= 0 && SnappingClient < MAX_CLIENTS)
	{
		int aSeatClients[MAX_SEATS];
		for(int Seat = 0; Seat < MAX_SEATS; Seat++)
			aSeatClients[Seat] = (Seat < m_Session.SeatCount() && !m_Session.IsBot(Seat)) ? m_Session.ClientInSeat(Seat) : -1;
		doudizhu::CaptureEmoticonRoutes(Projection, m_ProjectionInput, aSeatClients, m_Session.SeatCount(), ServerTick,
			&m_aEmoticonRoutes[SnappingClient]);
	}

	bool aUsedSnapIds[MAX_CLIENTS] = {};
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
		aUsedSnapIds[Client] = m_aClientOccupied[Client];
	if(SnappingClient >= 0 && SnappingClient < MAX_CLIENTS)
		aUsedSnapIds[SnappingClient] = true;

	SnapProjection(SnappingClient, Projection, aUsedSnapIds);

	// Chat stand-ins are snapped in the same tick as the rest of the view, so a
	// queued line can be delivered once the receiver has had the identity.
	if(SnappingClient >= 0)
	{
		SnapChatHeads(SnappingClient, ServerTick, aUsedSnapIds);
		SnapItemProjectiles(SnappingClient, Flow, ServerTick, aUsedSnapIds);
	}

	if(Config()->m_SvDdzTestProjectionDir[0] != '\0')
		DumpProjectionForTest(SnappingClient, Projection);

	m_ProjectionClientId = -1;
}

void CGameControllerDouDizhu::SnapProjection(int SnappingClient, const CProjection &Projection, bool *pUsedSnapIds)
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
		// Defense in depth: no projected object may ever emit a snapshot id
		// outside [0, MAX_CLIENTS) or duplicate an id already emitted in this
		// snapshot (a duplicate key breaks the client snapshot CRC and forces a
		// full-snapshot resync storm).
		if(Tee.m_Id < 0 || Tee.m_Id >= MAX_CLIENTS || (pUsedSnapIds != nullptr && pUsedSnapIds[Tee.m_Id]))
			continue;
		if(pUsedSnapIds != nullptr)
			pUsedSnapIds[Tee.m_Id] = true;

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
		// Every projected object uses TEAM_BLUE so the stock scoreboard, which
		// lists TEAM_RED and TEAM_SPECTATORS, never shows cards, buttons, avatars
		// or watcher copies. Real players are sent by CPlayer::Snap under their
		// own ids.
		const bool IsTablePerson = Tee.m_Role == EVisualRole::AVATAR || Tee.m_Role == EVisualRole::LOBBY_AVATAR;
		const bool IsSpectatorPerson = Tee.m_Role == EVisualRole::SPECTATOR_AVATAR;
		PlayerInfo.m_Team = TEAM_BLUE;
		PlayerInfo.m_Score = Tee.m_Score;
		PlayerInfo.m_Latency = 0;
		Server()->SnapNewItem(Tee.m_Id, PlayerInfo);

		// Only a spectator avatar carries its pose (direction, jump) and eye emote
		// over from the real character. Every other projected tee is a card, a
		// button or an object that has to stay neutral, because a moving body
		// would cover its own art. m_Tick stays 0 and the idle hook coordinates
		// stay 0 so stationary projections delta-compress to zero bytes instead
		// of being re-sent every snapshot tick.
		CNetObj_Character Character;
		doudizhu::FillProjectedCharacter(Character,
			round_to_int(Tee.m_X + Origin.x),
			round_to_int(Tee.m_Y + Origin.y),
			round_to_int(angle(vec2(Tee.m_TargetX, Tee.m_TargetY)) * 256.0f),
			IsSpectatorPerson ? Tee.m_Direction : 0,
			IsSpectatorPerson ? Tee.m_Jumped : 0,
			(IsSpectatorPerson || IsTablePerson) ? Tee.m_Emote : EMOTE_NORMAL);
		Server()->SnapNewItem(Tee.m_Id, Character);

		CNetObj_DDNetCharacter DDNetCharacter = {};
		// Collision and weapon/hook hit flags are disabled so the local tee can
		// walk, jump and hook around projected UI objects without the client's
		// prediction colliding with them. CHARACTERFLAG_SOLO and
		// CHARACTERFLAG_MOVEMENTS_DISABLED stay off because they would render
		// the cards and buttons translucent or frozen.
		DDNetCharacter.m_Flags = doudizhu::ProjectedCharacterFlags();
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
		case EClientFlow::LANGUAGE:
			str_format(aName, sizeof(aName), "projection-language-client%d", SnappingClient);
			break;
		case EClientFlow::RESOURCE:
			str_format(aName, sizeof(aName), "projection-resource-client%d", SnappingClient);
			break;
		case EClientFlow::LOBBY:
			str_format(aName, sizeof(aName), "projection-lobby-client%d", SnappingClient);
			break;
		case EClientFlow::VERIFICATION:
			str_format(aName, sizeof(aName), "projection-verification-client%d", SnappingClient);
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

	WriteProjectionFile(aName, Tick, SnappingClient, Projection);

	// Item 6 has to tell the lifted state apart from the post confirm state, so
	// every input frame also keeps a numbered snapshot. Only the most recent
	// ones are worth keeping; the count stops the directory from growing without
	// bound while a long hand is played.
	if(Config()->m_SvDdzTestInput && m_TestProjectionHistoryCount < MAX_TEST_PROJECTION_HISTORY)
	{
		char aHistory[96];
		str_format(aHistory, sizeof(aHistory), "%s-t%d-step%d", aName, Tick, m_TestInputStep);
		WriteProjectionFile(aHistory, Tick, SnappingClient, Projection);
		m_TestProjectionHistoryCount++;
	}
}

void CGameControllerDouDizhu::WriteProjectionFile(const char *pBaseName, int Tick, int ViewerClientId, const doudizhu::CProjection &Projection)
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
	// A header without substitutions: `str_format` rejects a call with no format
	// arguments at compile time.
	str_copy(aBuffer,
		"tick,role,slot,id,seat,relativeSeat,cardIndex,x,y,targetX,targetY,angle,name,skin,weapon,flags,freezeStart,freezeEnd,jumpedTotal,team,score,direction,jumped,emote,attackTick,verificationRound,selectionCount,seatRevealed\n",
		sizeof(aBuffer));
	io_write(File, aBuffer, str_length(aBuffer));

	// The code room's own state, copied into every row. A table, lobby or resource
	// dump carries zeros, so a reader can tell the two apart without guessing
	// from the roles. The values come from the challenge the viewer is answering,
	// which is what makes a refreshed round visible in the dump.
	int VerificationRound = 0;
	int SelectionCount = 0;
	if(m_ProjectionRegion == doudizhu::ERegion::VERIFICATION && ViewerClientId >= 0 && ViewerClientId < MAX_CLIENTS &&
		m_VerificationRoom.InRoom(ViewerClientId))
	{
		const doudizhu::CVerificationChallenge &Challenge = m_VerificationRoom.Challenge(ViewerClientId);
		VerificationRound = Challenge.m_Round;
		SelectionCount = Challenge.m_SelectionCount;
	}

	// Whether the seat of an object has publicly revealed its hand. This is a read
	// only copy of the authoritative session, so a dump reader can tell a public
	// hand from a private one instead of inferring it from a role plate or from
	// the skin. Objects without a seat, and every object of a view without a
	// settled landlord, carry 0. Nothing of this reaches a client snapshot: it is
	// part of the test dump only.
	const auto SeatRevealed = [this](const CVisualTee &Tee) -> int {
		if(Tee.m_Seat < 0 || Tee.m_Seat >= MAX_SEATS)
			return 0;
		return m_Session.Seat(Tee.m_Seat).m_Revealed ? 1 : 0;
	};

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
		if(Tee.m_Role == EVisualRole::AVATAR && Tee.m_RelativeSeat == 0 && Tee.m_Id == ViewerClientId)
		{
			float TargetX = 0.0f, TargetY = 1.0f;
			if(m_aLookTarget[Tee.m_Seat].m_Valid)
				SeatLookDirection(Tee.m_Seat, m_aLookTarget[Tee.m_Seat].m_X, m_aLookTarget[Tee.m_Seat].m_Y, ViewerSeat,
					m_Session.SeatCount(), &TargetX, &TargetY);
			else
			{
				const int LookSeat = m_aLookTargetSeat[Tee.m_Seat];
				if(LookSeat >= 0)
					LookDirection(0, RelativeSeat(LookSeat, ViewerSeat, m_Session.SeatCount()), &TargetX, &TargetY);
			}
			const int Team = ViewerClientId >= 0 && ViewerClientId < MAX_CLIENTS && GameServer()->m_apPlayers[ViewerClientId] != nullptr ?
				GameServer()->m_apPlayers[ViewerClientId]->GetTeam() : TEAM_BLUE;
			str_format(aBuffer, sizeof(aBuffer),
				"%d,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%s,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n",
				Tick, VisualRoleName(Tee.m_Role), Tee.m_Slot, Tee.m_Id, Tee.m_Seat, Tee.m_RelativeSeat, Tee.m_CardIndex,
				round_to_int(Origin.x + Tee.m_X), round_to_int(Origin.y + Tee.m_Y),
				round_to_int(TargetX * AIM_QUANTIZATION), round_to_int(TargetY * AIM_QUANTIZATION),
				round_to_int(angle(vec2(TargetX, TargetY)) * 256.0f),
				Tee.m_aName, Tee.m_aSkin[0] != '\0' ? Tee.m_aSkin : "default", -1,
				0, m_aFreezeStart[Tee.m_Seat], m_aFreezeEnd[Tee.m_Seat], 0, Team, Tee.m_Score,
				0, 0, Tee.m_Emote, 0, VerificationRound, SelectionCount, SeatRevealed(Tee));
			io_write(File, aBuffer, str_length(aBuffer));
			continue;
		}

		const int Team = TEAM_BLUE;
		str_format(aBuffer, sizeof(aBuffer),
			"%d,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%s,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n",
			Tick, VisualRoleName(Tee.m_Role), Tee.m_Slot, Tee.m_Id, Tee.m_Seat, Tee.m_RelativeSeat, Tee.m_CardIndex,
			round_to_int(Origin.x + Tee.m_X), round_to_int(Origin.y + Tee.m_Y),
			round_to_int(Tee.m_TargetX * AIM_QUANTIZATION), round_to_int(Tee.m_TargetY * AIM_QUANTIZATION),
			round_to_int(angle(vec2(Tee.m_TargetX, Tee.m_TargetY)) * 256.0f),
			RoleShowsName(Tee.m_Role) ? Tee.m_aName : "",
			Tee.m_aSkin[0] != '\0' ? Tee.m_aSkin : "default",
			-1, doudizhu::ProjectedCharacterFlags(), Tee.m_FreezeStart, Tee.m_FreezeEnd, 0, Team, Tee.m_Score,
			Tee.m_Direction, Tee.m_Jumped, Tee.m_Emote, 0, VerificationRound, SelectionCount, SeatRevealed(Tee));
		io_write(File, aBuffer, str_length(aBuffer));
	}

	io_close(File);
}
